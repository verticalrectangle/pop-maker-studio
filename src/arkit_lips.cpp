// arkit_lips.cpp — the wearer's lips on every ARKit frame (see arkit_lips.h).
#include "arkit_lips.h"
#include "arkit_cam.h"
#include <array>
#include <chrono>

using namespace arkit;

namespace {

constexpr int kCols = LipTracker::kCols, kRows = LipTracker::kRows, kAcross = LipTracker::kAcross;
constexpr float kRow = 0.25f, kInside = -6.f;           // mm between rows; the first row
constexpr int kSpare = 8;                               // rows a frame may be off by, each way

// The mesh runs in rings around the mouth, each with the same 19 points along a
// lip, corner to corner: one just outside the opening, the one that follows the
// border, one on the skin. [ring][upper, lower], the person's right to left.
constexpr int kRing[3][2][19] = {
    {{189, 405, 306, 1218, 121, 276, 289, 273, 264, 26, 699, 708, 724, 711, 570, 1217, 741, 835, 638},
     {189, 394, 187, 103, 106, 105, 97, 95, 93, 23, 542, 544, 546, 554, 555, 552, 636, 824, 638}},
    {{190, 396, 186, 104, 107, 108, 96, 94, 92, 21, 541, 543, 545, 557, 556, 553, 635, 826, 639},
     {190, 407, 117, 120, 122, 278, 287, 271, 262, 28, 697, 706, 722, 713, 571, 569, 566, 837, 639}},
    {{172, 398, 184, 101, 84, 85, 89, 70, 83, 0, 532, 519, 538, 534, 533, 550, 633, 828, 621},
     {172, 408, 118, 119, 116, 280, 285, 269, 260, 30, 695, 704, 720, 715, 565, 568, 567, 838, 621}}};

float row_mm(int h) { return kInside + (float)h * kRow; }
float lerp(float a, float b, float t) { return a + (b - a) * t; }

float interp(const float* x, const float* y, int n, float at) {
    int i = 0;
    while (i < n - 2 && x[i + 1] < at) ++i;
    const float f = std::clamp((at - x[i]) / std::max(x[i + 1] - x[i], 1e-3f), 0.f, 1.f);
    return y[i] + (y[i + 1] - y[i]) * f;
}

// Each value with half of what its neighbors have, ends kept.
void soften(float* v, int n, int passes) {
    while (passes-- > 0) {
        float was = v[0];
        for (int i = 1; i + 1 < n; ++i) {
            const float now = 0.25f * was + 0.5f * v[i] + 0.25f * v[i + 1];
            was = v[i];
            v[i] = now;
        }
    }
}

// How the skin moves against the mesh: a cubic along the lip outward, a line sideways.
constexpr int kBend = 4, kMove = kBend + 2;
struct Shapes {
    float v[kCols][kMove];
    Shapes() {
        for (int c = 0; c < kCols; ++c) {
            const float u = 2.f * (float)c / (float)(kCols - 1) - 1.f;
            v[c][0] = 1.f; v[c][1] = u; v[c][2] = 1.5f * u * u - 0.5f; v[c][3] = 2.5f * u * u * u - 1.5f * u;
            v[c][4] = 1.f; v[c][5] = u;
        }
    }
    float out(const float* a, int c) const { return a[0] + a[1] * v[c][1] + a[2] * v[c][2] + a[3] * v[c][3]; }
    float along(const float* a, int c) const { return a[4] + a[5] * v[c][5]; }
};
const Shapes kShapes;

// Solves the symmetric A·x = b in place; b becomes x.
void solve(float (&A)[kMove][kMove], float (&b)[kMove]) {
    for (int i = 0; i < kMove; ++i)
        for (int j = i + 1; j < kMove; ++j) {
            const float k = A[j][i] / std::max(A[i][i], 1e-9f);
            for (int c = i; c < kMove; ++c) A[j][c] -= k * A[i][c];
            b[j] -= k * b[i];
        }
    for (int i = kMove - 1; i >= 0; --i) {
        for (int c = i + 1; c < kMove; ++c) b[i] -= A[i][c] * b[c];
        b[i] /= std::max(A[i][i], 1e-9f);
    }
}

// The smoothest cheap path through the columns: cost[c][h] plus `stiff` ×
// (change of row, relative to `shape`)². Between rows by the parabola through
// the neighbors.
void best_path(const float (*cost)[kRows], const float* shape, float stiff, float* out) {
    constexpr int kStep = 8;
    static float acc[kCols][kRows];
    static int from[kCols][kRows];
    std::copy(cost[0], cost[0] + kRows, acc[0]);
    for (int c = 1; c < kCols; ++c) {
        const float bend = shape[c] - shape[c - 1];
        for (int h = 0; h < kRows; ++h) {
            float best = 1e30f;
            int g_best = h;
            for (int g = std::max(h - kStep, 0); g <= std::min(h + kStep, kRows - 1); ++g) {
                const float d = (float)(h - g) - bend, v = acc[c - 1][g] + stiff * d * d;
                if (v < best) { best = v; g_best = g; }
            }
            acc[c][h] = cost[c][h] + best;
            from[c][h] = g_best;
        }
    }
    int h = (int)(std::min_element(acc[kCols - 1], acc[kCols - 1] + kRows) - acc[kCols - 1]);
    for (int c = kCols - 1; c >= 0; --c) {
        float sub = 0.f;
        if (h > 0 && h < kRows - 1) {
            const float a = acc[c][h - 1], b = acc[c][h], d = acc[c][h + 1], k = a - 2.f * b + d;
            if (k > 1e-9f) sub = std::clamp(0.5f * (a - d) / k, -0.5f, 0.5f);
        }
        out[c] = (float)h + sub;
        h = from[c][h];
    }
}

}  // namespace

// ── This frame ───────────────────────────────────────────────────────────────
struct LipTracker::Frame {
    const ARKitFace3D& f;
    const ArkitPixels& px;
    const Cam& cam;
    const LipLandmarks& net;
    float ppmm = 1.f;
    // Where the mesh has the border, px, one mm outward from there, px, and how
    // squarely the lip faces the camera there, 0..1: no more than a guess at a slant.
    float at[2][kCols][2], out[2][kCols][2], trust[2][kCols];
    int ri = 0, bi = 2;

    Frame(const ARKitFace3D& face, const ArkitPixels& pixels, const Cam& camera, const LipLandmarks& landmarks)
        : f(face), px(pixels), cam(camera), net(landmarks) {
        if (px.bpp == 4 && !px.rgba) std::swap(ri, bi);
        for (int l = 0; l < 2; ++l)
            for (int c = 0; c < kCols; ++c) {
                const int i = std::min(c / 2, 17);
                const float t = 0.5f * (float)c - (float)i;
                V3 p[3];
                for (int k = 0; k < 3; ++k) p[k] = vert(f, kRing[k][l][i]) * (1.f - t) + vert(f, kRing[k][l][i + 1]) * t;
                float q[2] = {};
                cam.to_px(p[1], at[l][c][0], at[l][c][1]);
                cam.to_px(p[1] + normalize(p[2] - p[0]) * 1e-3f, q[0], q[1]);
                out[l][c][0] = q[0] - at[l][c][0];
                out[l][c][1] = q[1] - at[l][c][1];
                const float turn = lip_turn(p[1].x);
                const float facing = dot(cam.view_dir(v3(std::sin(turn), 0.f, std::cos(turn))), normalize(cam.view_point(p[1]) * -1.f));
                trust[l][c] = std::clamp((facing - 0.25f) / 0.3f, 0.02f, 1.f);
            }
        const V3 mid = cam.view_point(vert(f, kRing[1][0][9]));
        ppmm = 0.5f * cam.proj[5] * cam.H / std::max(-mid.z, 0.05f) * 1e-3f;
    }
    // Column c, between two of them too: where it starts and one mm outward.
    void column(int l, float c, float p[2], float d[2]) const {
        c = std::clamp(c, 0.f, (float)(kCols - 1));
        const int i = std::min((int)c, kCols - 2);
        const float t = c - (float)i;
        for (int k = 0; k < 2; ++k) {
            p[k] = lerp(at[l][i][k], at[l][i + 1][k], t);
            d[k] = lerp(out[l][i][k], out[l][i + 1][k], t);
        }
    }
    // Mean over a millimetre in the direction (tx, ty) px.
    Cell cell(float x, float y, float tx, float ty) const {
        float sum[3] = {0.f, 0.f, 0.f};
        for (int k = -1; k <= 1; ++k) {
            const float fx = std::clamp(x + (float)k * tx - 0.5f, 0.f, (float)px.w - 1.01f);
            const float fy = std::clamp(y + (float)k * ty - 0.5f, 0.f, (float)px.h - 1.01f);
            const int ix = (int)fx, iy = (int)fy;
            const float ax = fx - (float)ix, ay = fy - (float)iy;
            const uint8_t* p = px.data + (size_t)iy * (size_t)px.stride + (size_t)ix * (size_t)px.bpp;
            const uint8_t* q = p + px.stride;
            const float w[4] = {(1.f - ax) * (1.f - ay), ax * (1.f - ay), (1.f - ax) * ay, ax * ay};
            auto add = [&](float& to, int ch) { to += w[0] * p[ch] + w[1] * p[px.bpp + ch] + w[2] * q[ch] + w[3] * q[px.bpp + ch]; };
            add(sum[0], ri); add(sum[1], 1); add(sum[2], bi);
        }
        // Redder and less yellow, free of exposure: what blood under thin skin does.
        const float all = std::max(sum[0] + sum[1] + sum[2], 12.f);
        return {(0.65f * sum[0] - 1.35f * sum[1] + 0.7f * sum[2]) / all, std::log(all * (1.f / 9.f))};
    }
    // A column of `n` cells from `from` mm on, every `step` mm.
    void strip(int l, float c, float from, float step, int n, Cell* to) const {
        float p[2], d[2], a[2], b[2], skip[2];
        column(l, c, p, d);
        column(l, c - 0.5f, a, skip);
        column(l, c + 0.5f, b, skip);
        const float tx = b[0] - a[0], ty = b[1] - a[1], k = 0.5f * ppmm / std::max(std::hypot(tx, ty), 1e-3f);
        for (int h = 0; h < n; ++h) {
            const float mm = from + (float)h * step;
            to[h] = cell(p[0] + d[0] * mm, p[1] + d[1] * mm, tx * k, ty * k);
        }
    }
    // Where the landmarks' border crosses column c, mm; false when it does not.
    bool net_mm(int l, float c, float& mm) const {
        float p[2], d[2];
        column(l, c, p, d);
        bool any = false;
        for (int j = 0; j + 1 < kMpLipPts; ++j) {
            const float *a = net.p[0][l][j], *b = net.p[0][l][j + 1];
            const float sx = b[0] - a[0], sy = b[1] - a[1], det = sx * d[1] - d[0] * sy;
            if (std::fabs(det) < 1e-4f) continue;
            const float qx = a[0] - p[0], qy = a[1] - p[1];
            const float h = (sx * qy - qx * sy) / det, t = (d[0] * qy - d[1] * qx) / det;
            if (t < -0.02f || t > 1.02f || std::fabs(h) > 10.f || (any && std::fabs(h) > std::fabs(mm))) continue;
            mm = h;
            any = true;
        }
        return any;
    }
    // The landmarks' border on every column of a lip, mm outward from the mesh's.
    void net_line(const Side& s, int l, float* to) const {
        int first = -1, last = -1;
        for (int c = 0; c < kCols; ++c) {
            float mm = 0.f;
            if (!net_mm(l, (float)c + s.slide[c], mm)) continue;
            to[c] = mm;
            if (first < 0) first = c;
            for (int g = last + 1; last >= 0 && g < c; ++g) to[g] = lerp(to[last], mm, (float)(g - last) / (float)(c - last));
            last = c;
        }
        for (int c = 0; c < kCols; ++c)
            if (first < 0) to[c] = 0.f;
            else if (c < first) to[c] = to[first];
            else if (c > last) to[c] = to[last];
    }
};

// ── The border ───────────────────────────────────────────────────────────────

// Finds the border on the averaged strip: lip inside it, skin beyond. `from` is
// where it was thought to be, which tells whose color is whose. Returns how well
// the two can be told apart, 0..1.
float LipTracker::find_border(Side& s, const float* from, int l, float* found) const {
    constexpr int kSpan = 12;                             // rows compared on either side
    float skin[kCols], lip = 0.f, n_lip = 0.f, beside = 0.f;
    constexpr int kFirst = kCols / 4, kLast = kCols - kCols / 4;
    for (int c = 0; c < kCols; ++c) {
        float sum = 0.f, n = 0.f;
        for (int h = 0; h < kRows; ++h) {
            const float mm = row_mm(h) - from[c];
            if (mm > 2.f && mm < 7.f) { sum += s.mean[c][h].red; n += 1.f; }
            if (mm > -3.2f && mm < -0.8f && c >= kFirst && c < kLast) { lip += s.mean[c][h].red; n_lip += 1.f; }
        }
        skin[c] = n > 0.f ? sum / n : s.mean[c][kRows - 1].red;
    }
    soften(skin, kCols, 4);
    for (int c = kFirst; c < kLast; ++c) beside += skin[c] / (float)(kLast - kFirst);
    const float apart = (n_lip > 0.f ? lip / n_lip : beside) - beside;
    const float clear = std::clamp((apart - 0.01f) / 0.02f, 0.f, 1.f);
    // The palest vermilion is lip as well, so no more than a small step is asked for.
    const float full = std::clamp(apart, 0.012f, 0.03f);

    static float cost[kCols][kRows];
    float want[kCols];
    for (int c = 0; c < kCols; ++c) {
        float sum[kRows + kSpan + 1];
        sum[0] = 0.f;
        for (int h = 0; h < kRows + kSpan; ++h)
            sum[h + 1] = sum[h] + (h < kRows ? std::clamp((s.mean[c][h].red - skin[c]) / full, -0.3f, 1.3f) : 0.f) - 0.45f;
        want[c] = (s.net[c] - kInside) / kRow;
        for (int h = 0; h < kRows; ++h) {
            const float gain = 2.f * sum[h] - sum[std::max(h - kSpan, 0)] - sum[h + kSpan], d = (float)h - want[c];
            cost[c][h] = -0.5f * clear * gain + (l ? 0.001f : 0.003f) * d * d + (h < 4 ? 5.f : 0.f);
        }
    }
    // The upper lip's bow is worth keeping where its color fades.
    best_path(cost, want, l ? 0.025f : 0.25f, found);
    soften(found, kCols, 2);
    for (int c = 0; c < kCols; ++c) found[c] = (found[c] - 0.5f) * kRow + kInside;
    return clear;
}

// The border as this one picture shows it.
void LipTracker::start(const Frame& fr, int l) {
    Side& s = side_[l];
    std::fill(s.off, s.off + kCols, 0.f);
    std::fill(s.slide, s.slide + kCols, 0.f);
    s.shift = s.stretch = 0.f;
    std::fill(s.seen, s.seen + kCols, 1.f / 30.f);
    for (int c = 0; c < kCols; ++c) fr.strip(l, (float)c, kInside, kRow, kRows, s.mean[c]);
    std::memcpy(s.last, s.mean, sizeof(s.last));
    fr.net_line(s, l, s.net);
    std::copy(s.net, s.net + kCols, s.border);
    for (int pass = 0; pass < 3; ++pass) {
        float found[kCols];
        find_border(s, s.border, l, found);
        std::copy(found, found + kCols, s.border);
    }
}

void LipTracker::follow(const Frame& fr, int l, float dt) {
    Side& s = side_[l];
    const float* trust = fr.trust[l];

    // Far off? The average, and the border on it, tried up to five millimetres
    // either way, and wherever the landmarks say the border went.
    constexpr int kFar = 10, kCoarse = 14 * 2 + 1, kThin = kCols / 2 + 1;
    static Cell coarse[kThin][kCoarse + 2 * kFar];
    for (int c = 0; c < kThin; ++c)
        fr.strip(l, (float)(2 * c) + s.slide[2 * c], s.off[2 * c] + kInside - 0.5f * (float)kFar, 0.5f, kCoarse + 2 * kFar, coarse[c]);
    auto unlike = [&](const float* a) {
        static Cell at[kThin][kCoarse];
        float red = 0.f, weight = 0.f;
        for (int c = 0; c < kThin; ++c) {
            const float x = std::clamp(kShapes.out(a, 2 * c) * 2.f, -(float)kFar, (float)kFar - 0.001f) + (float)kFar;
            const int i = (int)x;
            const float t = x - (float)i;
            for (int h = 0; h < kCoarse; ++h) {
                const float mm = kInside + 0.5f * (float)h - s.border[2 * c];
                if (mm < -3.f || mm > 5.f) continue;
                const Cell &p = coarse[c][h + i], &q = coarse[c][h + i + (t > 0.f ? 1 : 0)];
                at[c][h] = {lerp(p.red, q.red, t), lerp(p.luma, q.luma, t)};
                red += trust[2 * c] * (at[c][h].red - s.mean[2 * c][2 * h].red);
                weight += trust[2 * c];
            }
        }
        red /= std::max(weight, 1e-6f);                   // the light may have turned redder as a whole
        float apart = 0.f, edge = 0.f, edge_weight = 0.f;
        for (int c = 0; c < kThin; ++c) {
            float luma = 0.f, n = 0.f, in = 0.f, n_in = 0.f, out = 0.f, n_out = 0.f, sum = 0.f;
            for (int h = 0; h < kCoarse; ++h) {
                const float mm = kInside + 0.5f * (float)h - s.border[2 * c];
                if (mm < -3.f || mm > 5.f) continue;
                luma += at[c][h].luma - s.mean[2 * c][2 * h].luma;
                n += 1.f;
                if (mm < -0.2f) { in += at[c][h].red; n_in += 1.f; }
                else if (mm > 0.2f && mm < 3.f) { out += at[c][h].red; n_out += 1.f; }
            }
            luma /= std::max(n, 1.f);
            for (int h = 0; h < kCoarse; ++h) {
                const float mm = kInside + 0.5f * (float)h - s.border[2 * c];
                if (mm < -3.f || mm > 5.f) continue;
                const Cell& was = s.mean[2 * c][2 * h];
                const float r = (at[c][h].red - was.red - red) * 100.f, y = (at[c][h].luma - was.luma - luma) * 22.f;
                sum += std::min(r * r + y * y, 6.f);
            }
            apart += trust[2 * c] * sum;
            if (c < 3 || c >= kThin - 3 || n_in < 1.f || n_out < 1.f) continue;
            edge += trust[2 * c] * std::clamp((in / n_in - out / n_out) / 0.03f, -0.5f, 1.f);
            edge_weight += trust[2 * c];
        }
        return apart / std::max(weight, 1e-6f) - 3.f * edge / std::max(edge_weight, 1e-6f);
    };
    float net[kCols], jump[kMove] = {};
    fr.net_line(s, l, net);
    const float stay = unlike(jump);
    float best = stay - 0.3f;
    for (int k = -kFar; k <= kFar; ++k) {
        const float a[kMove] = {0.5f * (float)k}, v = unlike(a) + 0.04f * a[0] * a[0];
        if (k && v < best) { best = v; std::copy(a, a + kMove, jump); }
    }
    float A[kMove][kMove] = {}, told[kMove] = {};         // the shape nearest to the landmarks' own move
    for (int c = 3; c < kCols - 3; ++c)
        for (int i = 0; i < kBend; ++i) {
            told[i] += trust[c] * kShapes.v[c][i] * (net[c] - s.off[c] - s.net[c]);
            for (int j = 0; j < kBend; ++j) A[i][j] += trust[c] * kShapes.v[c][i] * kShapes.v[c][j];
        }
    for (int i = 0; i < kMove; ++i) A[i][i] += i < kBend ? 0.3f : 1e3f;
    solve(A, told);
    if (unlike(told) + 0.5f * std::fabs(told[0]) < best) std::copy(told, told + kMove, jump);

    // This frame's strip, laid onto the last one's.
    constexpr int kWide = kRows + 2 * kSpare;
    static Cell now[kCols][kWide];
    for (int c = 0; c < kCols; ++c)
        fr.strip(l, (float)c + s.slide[c], s.off[c] + kShapes.out(jump, c) + kInside - kRow * (float)kSpare, kRow, kWide, now[c]);
    auto moved = [&](const float* a, int c, int h) {
        const float x = std::clamp((float)(h + kSpare) + kShapes.out(a, c) / kRow, 0.f, (float)kWide - 1.001f);
        const float y = std::clamp((float)c + kShapes.along(a, c), 0.f, (float)kCols - 1.001f);
        const int i = (int)x, j = (int)y;
        const float t = x - (float)i, u = y - (float)j;
        const Cell &p = now[j][i], &q = now[j][i + 1], &r = now[j + 1][i], &v = now[j + 1][i + 1];
        return Cell{lerp(lerp(p.red, q.red, t), lerp(r.red, v.red, t), u), lerp(lerp(p.luma, q.luma, t), lerp(r.luma, v.luma, t), u)};
    };
    constexpr float kRed = 100.f, kLuma = 50.f;           // one over what counts as a difference
    int first[kCols], last[kCols];
    for (int c = 0; c < kCols; ++c) {
        first[c] = std::clamp((int)std::ceil((s.border[c] - 3.f - kInside) / kRow), 0, kRows - 4);
        last[c] = std::clamp((int)std::floor((s.border[c] + 5.f - kInside) / kRow), first[c] + 1, kRows - 1);
    }
    float a[kMove] = {}, rms = 0.f;
    for (int round = 0;; ++round) {
        static Cell diff[kCols][kRows];
        float red = 0.f, weight = 0.f;
        for (int c = 0; c < kCols; ++c) {
            float luma = 0.f;
            for (int h = first[c]; h <= last[c]; ++h) {
                const Cell m = moved(a, c, h);
                diff[c][h] = {m.red - s.last[c][h].red, m.luma - s.last[c][h].luma};
                red += trust[c] * diff[c][h].red;
                luma += diff[c][h].luma;
            }
            luma /= (float)(last[c] - first[c] + 1);
            for (int h = first[c]; h <= last[c]; ++h) diff[c][h].luma -= luma;
            weight += trust[c] * (float)(last[c] - first[c] + 1);
        }
        red /= std::max(weight, 1e-6f);
        float A[kMove][kMove] = {}, b[kMove] = {}, sum = 0.f;
        for (int c = 0; c < kCols; ++c) {
            const int c0 = std::max(c - 1, 0), c1 = std::min(c + 1, kCols - 1);
            for (int h = first[c]; h <= last[c]; ++h) {
                const float r = (diff[c][h].red - red) * kRed, y = diff[c][h].luma * kLuma, e = r * r + y * y;
                sum += trust[c] * e;
                const float w = trust[c] / (1.f + e / 6.f) * (h < 4 || h >= kRows - 4 ? 0.3f : 1.f);
                const int h0 = std::max(h - 1, 0), h1 = std::min(h + 1, kRows - 1);
                const float per_mm = 1.f / ((float)(h1 - h0) * kRow), per_col = 1.f / (float)(c1 - c0);
                const float or_ = (s.last[c][h1].red - s.last[c][h0].red) * per_mm * kRed, oy = (s.last[c][h1].luma - s.last[c][h0].luma) * per_mm * kLuma;
                const float ar = (s.last[c1][h].red - s.last[c0][h].red) * per_col * kRed, ay = (s.last[c1][h].luma - s.last[c0][h].luma) * per_col * kLuma;
                const float oo = w * (or_ * or_ + oy * oy), oa = w * (or_ * ar + oy * ay), aa = w * (ar * ar + ay * ay);
                const float oe = w * (or_ * r + oy * y), ae = w * (ar * r + ay * y);
                const float* v = kShapes.v[c];
                for (int i = 0; i < kMove; ++i) {
                    b[i] -= (i < kBend ? oe : ae) * v[i];
                    for (int j = i; j < kMove; ++j) A[i][j] += (j < kBend ? oo : i < kBend ? oa : aa) * v[i] * v[j];
                }
            }
        }
        rms = std::sqrt(sum / std::max(weight, 1e-6f));
        if (round == 4) break;
        constexpr float kHold[kMove] = {2.f, 6.f, 12.f, 20.f, 2.f, 4.f};
        for (int i = 0; i < kMove; ++i) {
            A[i][i] += kHold[i];
            for (int j = 0; j < i; ++j) A[i][j] = A[j][i];
        }
        solve(A, b);
        float most = 0.f;
        for (int i = 0; i < kMove; ++i) { a[i] += b[i]; most = std::max(most, std::fabs(b[i])); }
        if (most < 0.004f) round = 3;                     // once more, for what is left over
    }
    const float same = 1.f / (1.f + std::pow(rms / 2.5f, 4.f));

    // Into the average, as much as this frame can be believed.
    static Strip laid;
    for (int c = 0; c < kCols; ++c)
        for (int h = 0; h < kRows; ++h) laid[c][h] = moved(a, c, h);
    std::memcpy(s.last, laid, sizeof(s.last));
    s.shift = std::clamp(s.shift + a[4], -6.f, 6.f) * (1.f - dt / 10.f);
    s.stretch = std::clamp(s.stretch + a[5], -3.f, 3.f) * (1.f - std::min(dt, 0.5f));
    for (int c = 0; c < kCols; ++c) s.slide[c] = s.shift + s.stretch * kShapes.v[c][5];
    for (int c = 0; c < kCols; ++c) {
        const float slid = kShapes.out(jump, c) + kShapes.out(a, c);
        s.off[c] += slid;
        // The faster the skin itself moves, the less the average is worth. When
        // only the mesh jerked, the picture stood still.
        float p[2], d[2];
        fr.column(l, (float)c + s.slide[c], p, d);
        for (int k = 0; k < 2; ++k) p[k] += d[k] * (s.off[c] + s.border[c]);
        const float went = std::hypot(p[0] - s.drawn[c][0], p[1] - s.drawn[c][1]) / fr.ppmm;
        s.seen[c] *= std::exp(-std::min(std::fabs(slid), went));
    }
    for (int c = 0; c < kCols; ++c) {
        const float w = dt * same * trust[c];
        s.seen[c] *= 0.3f + 0.7f * same;
        const float k = w / (s.seen[c] + w);
        for (int h = 0; h < kRows; ++h) {
            s.mean[c][h].red += (laid[c][h].red - s.mean[c][h].red) * k;
            s.mean[c][h].luma += (laid[c][h].luma - s.mean[c][h].luma) * k;
        }
        s.net[c] += (net[c] - s.off[c] - s.net[c]) * k;
        s.seen[c] = std::min(s.seen[c] + w, 0.7f);
    }
    float found[kCols];
    find_border(s, s.border, l, found);
    for (int c = 0; c < kCols; ++c) {
        const float young = std::min(0.7f / std::max(s.seen[c], 0.05f), 8.f);
        const float ease = 1.f - std::exp(-dt * young / 0.2f), most = 3.f * young * dt;
        s.border[c] += std::clamp((found[c] - s.border[c]) * ease * trust[c], -most, most);
    }
}

// ── The mouth between the borders ────────────────────────────────────────────
// Columns upright on the line between the corners of the mouth, heights in px
// toward the chin.
struct LipTracker::Mouth {
    float corner[2], along[2], chin[2], wide = 1.f;
    float x[kAcross], border[2][kAcross], seam[kAcross], gap[kAcross];

    void to_px(float ax, float ay, float p[2]) const {
        for (int k = 0; k < 2; ++k) p[k] = corner[k] + along[k] * ax + chin[k] * ay;
    }
    void from_px(const float p[2], float& ax, float& ay) const {
        const float dx = p[0] - corner[0], dy = p[1] - corner[1];
        ax = dx * along[0] + dy * along[1];
        ay = dx * chin[0] + dy * chin[1];
    }
    // The line through the points, corner to corner, at every column. The mesh
    // folds back under the corners, so its first and last points may not count.
    void line(const float (*p)[2], int n, float* y) const {
        float ax[kCols], ay[kCols], xs[kCols + 2], ys[kCols + 2];
        int from = 0, to = n - 1, m = 1;
        for (int i = 0; i < n; ++i) {
            from_px(p[i], ax[i], ay[i]);
            if (i < n / 2 && ax[i] < ax[from]) from = i;
        }
        for (int i = n - 1; i >= n / 2; --i) if (ax[i] > ax[to]) to = i;
        xs[0] = ys[0] = 0.f;
        for (int i = from; i <= to; ++i) {
            if (ax[i] <= xs[m - 1] + 0.01f * wide || ax[i] >= 0.99f * wide) continue;
            xs[m] = ax[i]; ys[m++] = ay[i];
        }
        xs[m] = wide; ys[m++] = 0.f;
        for (int c = 0; c < kAcross; ++c) y[c] = interp(xs, ys, m, x[c]);
    }
};

// How far below (+) `m.corner` the corner of the mouth is, mm: closed or open,
// the line between the lips runs into it dark, and the landmarks' corner may
// sit above or below that line. `e`: 0 the person's right, 1 the left.
float LipTracker::corner_height(const Frame& fr, const Mouth& m, int e) const {
    constexpr int kIn = 7, kUp = 14, kTall = 2 * kUp + 1, kArm = 4;   // 1 mm by 0.25 mm
    float cost[kIn][kTall], acc[kIn][kTall];
    int from[kIn][kTall];
    const float dir = e ? -1.f : 1.f, start = e ? m.wide : 0.f;
    for (int i = 0; i < kIn; ++i) {
        float luma[kTall + 2 * kArm];
        for (int h = 0; h < kTall + 2 * kArm; ++h) {
            float p[2];
            m.to_px(start + dir * (1.f + (float)i) * fr.ppmm, (float)(h - kUp - kArm) * 0.25f * fr.ppmm, p);
            luma[h] = fr.cell(p[0], p[1], m.along[0] * 0.35f * fr.ppmm, m.along[1] * 0.35f * fr.ppmm).luma;
        }
        for (int h = 0; h < kTall; ++h) {
            const float mm = 0.25f * (float)(h - kUp);
            cost[i][h] = -3.f * std::clamp(0.5f * (luma[h] + luma[h + 2 * kArm]) - luma[h + kArm], -0.1f, 0.35f) + 0.015f * mm * mm;
            acc[i][h] = cost[i][h];
            if (!i) continue;
            float best = 1e30f;
            for (int g = std::max(h - 5, 0); g <= std::min(h + 5, kTall - 1); ++g) {
                const float d = 0.25f * (float)(h - g), v = acc[i - 1][g] + 0.1f * d * d;
                if (v < best) { best = v; from[i][h] = g; }
            }
            acc[i][h] += best;
        }
    }
    int h = (int)(std::min_element(acc[kIn - 1], acc[kIn - 1] + kTall) - acc[kIn - 1]);
    float y[kIn];
    for (int i = kIn - 1; i >= 0; --i) {
        y[i] = 0.25f * (float)(h - kUp);
        if (i) h = from[i][h];
    }
    // Straight on from the outer half.
    const float near = (y[0] + y[1] + y[2]) / 3.f, far = (y[3] + y[4] + y[5]) / 3.f;
    return std::clamp(near - (far - near) * 0.67f, -4.f, 4.f);
}

// Where the lips part: a line while they are closed, an opening otherwise.
void LipTracker::opening(const Frame& fr, Mouth& m) const {
    constexpr int kDown = 44;
    static Cell cell[kAcross][kDown];
    float step[kAcross], net[2][kAcross];
    const float mm = 1.f / fr.ppmm;
    for (int l = 0; l < 2; ++l) m.line(fr.net.p[1][l], kMpLipPts, net[l]);
    for (int c = 0; c < kAcross; ++c) {
        step[c] = std::max(m.border[1][c] - m.border[0][c], 0.1f) / (float)(kDown - 1);
        for (int h = 0; h < kDown; ++h) {
            float p[2];
            m.to_px(m.x[c], m.border[0][c] + step[c] * (float)h, p);
            cell[c][h] = fr.cell(p[0], p[1], m.along[0] * 0.4f * fr.ppmm, m.along[1] * 0.4f * fr.ppmm);
        }
    }
    // What this wearer's lips look like, from just inside their borders.
    float red = 1e9f, luma = 1e9f;
    for (const Side& s : side_) {
        float r = 0.f, y = 0.f, n = 0.f;
        for (int c = kCols / 4; c < kCols - kCols / 4; ++c)
            for (int h = 0; h < kRows; ++h) {
                const float in = s.border[c] - row_mm(h);
                if (in < 0.6f || in > 2.6f) continue;
                r += s.mean[c][h].red; y += s.last[c][h].luma; n += 1.f;
            }
        red = std::min(red, r / std::max(n, 1.f));
        luma = std::min(luma, y / std::max(n, 1.f));
    }

    // Closed lips meet in the darkest line across the mouth, near where the
    // landmarks see it.
    static float cost[kAcross][kDown], acc[kAcross][kDown];
    static int from[kAcross][kDown];
    for (int c = 0; c < kAcross; ++c)
        for (int h = 0; h < kDown; ++h) {
            const int far = std::max((int)std::lround(1.1f / std::max(step[c] * mm, 0.05f)), 1);
            const float around = 0.5f * (cell[c][std::max(h - far, 0)].luma + cell[c][std::min(h + far, kDown - 1)].luma);
            const float off = (m.border[0][c] + step[c] * (float)h - 0.5f * (net[0][c] + net[1][c])) * mm;
            const float rim = std::min({(float)h, (float)(kDown - 1 - h), 4.f}) * 0.25f;
            cost[c][h] = -3.f * std::clamp(around - cell[c][h].luma, -0.3f, 0.6f) + 0.02f * std::min(off * off, 9.f) + 0.6f * (1.f - rim);
        }
    std::copy(cost[0], cost[0] + kDown, acc[0]);
    for (int c = 1; c < kAcross; ++c)
        for (int h = 0; h < kDown; ++h) {
            float best = 1e30f;
            const float y = m.border[0][c] + step[c] * (float)h;
            for (int g = std::max(h - 12, 0); g <= std::min(h + 12, kDown - 1); ++g) {
                const float d = (y - m.border[0][c - 1] - step[c - 1] * (float)g) * mm, v = acc[c - 1][g] + 0.25f * d * d;
                if (v < best) { best = v; from[c][h] = g; }
            }
            acc[c][h] = cost[c][h] + best;
        }
    int at = (int)(std::min_element(acc[kAcross - 1], acc[kAcross - 1] + kDown) - acc[kAcross - 1]);
    for (int c = kAcross - 1; c >= 0; --c) {
        m.seam[c] = m.border[0][c] + step[c] * (float)at;
        if (c) at = from[c][at];
    }

    // An open mouth shows its dark, or teeth: grayer than any lip.
    float top[kAcross], low[kAcross], wide = 0.f;
    for (int c = 0; c < kAcross; ++c) {
        top[c] = low[c] = m.seam[c];
        const float saw = (net[1][c] - net[0][c]) * mm;
        float best = 0.f, sum = 0.f, begin = 0.f;
        for (int h = 0; h < kDown; ++h) {
            const float y = m.border[0][c] + step[c] * (float)h, in = (y - m.border[0][c]) * mm, on = (m.border[1][c] - y) * mm;
            if (in < 1.f || on < 1.5f) continue;          // some lip is always left
            const float dark = std::clamp((luma - cell[c][h].luma - 0.08f) / 0.25f, -1.f, 1.2f);
            const float gray = std::clamp((red - cell[c][h].red - 0.01f) / 0.03f, -0.2f, 1.2f);
            const float told = saw > 0.7f && y > net[0][c] && y < net[1][c] ? 0.15f : -0.05f;
            const float open = std::clamp(dark + gray + told - 0.5f, -0.6f, 0.6f) * step[c] * mm;
            if (sum <= 0.f) { sum = 0.f; begin = y - 0.5f * step[c]; }
            sum += open;
            if (sum > best) { best = sum; top[c] = begin; low[c] = y + 0.5f * step[c]; }
        }
        if (best < 0.35f) top[c] = low[c] = m.seam[c];
        else {
            // A tongue raised behind the teeth is as red as a lip and touches the
            // upper one. That lip never grows as the mouth opens, and the landmarks
            // know where it ends unless they are nowhere near it.
            const float net_tall = saw > 1.f ? 0.9f * (net[0][c] - m.border[0][c]) * mm : 1e9f, rest = rest_[c];
            const float tall = std::max(std::min(net_tall, 1.05f * rest), 0.7f * rest);
            const float over = (top[c] - m.border[0][c]) * mm - tall;
            if (over > 0.f) top[c] -= over / mm * smooth01((over - 0.6f) / 0.6f);
        }
        if (c >= kAcross / 5 && c < kAcross - kAcross / 5)
            wide += (low[c] - top[c]) * mm > 1.2f ? 1.f / (float)(kAcross - 2 * (kAcross / 5)) : 0.f;
    }
    const float real = smooth01((wide - 0.12f) / 0.2f);
    for (int c = 0; c < kAcross; ++c) {
        const float t = (float)c / (float)(kAcross - 1), end = smooth01((std::min(t, 1.f - t) - 0.03f) / 0.1f);
        // One column's highlight or gap between teeth is outvoted by its neighbors.
        std::array<float, 5> a, b;
        for (int k = 0; k < 5; ++k) {
            const int g = std::clamp(c + k - 2, 0, kAcross - 1);
            a[(size_t)k] = m.seam[g] - top[g];
            b[(size_t)k] = low[g] - m.seam[g];
        }
        std::nth_element(a.begin(), a.begin() + 2, a.end());
        std::nth_element(b.begin(), b.begin() + 2, b.end());
        const float up = a[2] * real * end, down = b[2] * real * end;
        m.gap[c] = std::max(up + down, 0.f);
        net[0][c] = 0.5f * (down - up);
    }
    for (int c = 0; c < kAcross; ++c) m.seam[c] += net[0][c];
    soften(m.seam, kAcross, 2);
    soften(m.gap, kAcross, 2);
}

// ── All of it ────────────────────────────────────────────────────────────────

void LipTracker::update(ARKitFace3D* f, const ArkitPixels& px, const Cam& cam, const LipLandmarks& net, float dt) {
    const auto t0 = std::chrono::steady_clock::now();
    const Frame fr(*f, px, cam, net);
    const bool fresh = !started_;
    for (int l = 0; l < 2; ++l) {
        if (fresh) start(fr, l);
        else follow(fr, l, dt);
    }
    started_ = true;

    // The corners of the mouth, where the landmark net is at its best, held on
    // the mesh.
    Mouth m;
    float end[2][2], down[2] = {fr.out[1][kCols / 2][0], fr.out[1][kCols / 2][1]};
    auto frame_mouth = [&] {
        m.wide = std::max(std::hypot(end[1][0] - end[0][0], end[1][1] - end[0][1]), 1.f);
        for (int k = 0; k < 2; ++k) { m.corner[k] = end[0][k]; m.along[k] = (end[1][k] - end[0][k]) / m.wide; }
        m.chin[0] = -m.along[1]; m.chin[1] = m.along[0];
        if (m.chin[0] * down[0] + m.chin[1] * down[1] < 0.f) { m.chin[0] = -m.chin[0]; m.chin[1] = -m.chin[1]; }
    };
    for (int e = 0; e < 2; ++e)
        for (int k = 0; k < 2; ++k) end[e][k] = net.p[0][0][e ? kMpLipPts - 1 : 0][k];
    frame_mouth();
    const float height[2] = {corner_height(fr, m, 0), corner_height(fr, m, 1)};
    for (int e = 0; e < 2; ++e) {
        const V3 v = vert(*f, kRing[1][0][e ? 18 : 0]);
        const V3 seen = (lift(cam, end[e][0] + m.chin[0] * height[e] * fr.ppmm, end[e][1] + m.chin[1] * height[e] * fr.ppmm, v) - v) * 1e3f;
        const float w = dt * fr.trust[0][e ? kCols - 1 : 0], k = fresh ? 1.f : w / (corner_seen_[e] + w);
        const float most = fresh ? 8.f : 6.f * dt;
        corner_[e][0] += std::clamp((std::clamp(seen.x, -8.f, 8.f) - corner_[e][0]) * k, -most, most);
        corner_[e][1] += std::clamp((std::clamp(seen.y, -8.f, 8.f) - corner_[e][1]) * k, -most, most);
        corner_seen_[e] = fresh ? 1.f / 30.f : std::min(corner_seen_[e] + w, 0.3f);
        cam.to_px(v + v3(corner_[e][0], corner_[e][1], 0.f) * 1e-3f, end[e][0], end[e][1]);
    }
    frame_mouth();
    for (int c = 0; c < kAcross; ++c) m.x[c] = m.wide * (float)c / (float)(kAcross - 1);
    for (int l = 0; l < 2; ++l) {
        Side& s = side_[l];
        float p[kCols][2];
        for (int c = 0; c < kCols; ++c) {
            float d[2];
            fr.column(l, (float)c + s.slide[c], p[c], d);
            for (int k = 0; k < 2; ++k) p[c][k] += d[k] * (s.off[c] + s.border[c]);
            for (int k = 0; k < 2; ++k) s.drawn[c][k] = p[c][k];
        }
        m.line(p, kCols, m.border[l]);
    }
    for (int c = 0; c < kAcross; ++c) m.border[1][c] = std::max(m.border[1][c], m.border[0][c]);
    if (fresh) {                                          // until the mouth has been seen shut
        float inner[kAcross];
        m.line(net.p[1][0], kMpLipPts, inner);
        for (int c = 0; c < kAcross; ++c) rest_[c] = std::max(inner[c] - m.border[0][c], 0.f) / fr.ppmm;
    }
    opening(fr, m);

    // Each lip's height from its border to the opening moves with the lip, so
    // only talk and noise are left in it: calm at rest, quick when a stretch of
    // the lip changes together.
    auto ease = [dt](float hz) { return 1.f / (1.f + 1.f / (6.2831853f * hz * dt)); };
    for (int l = 0; l < 2; ++l) {
        float now[kAcross], speed[kAcross];
        for (int c = 0; c < kAcross; ++c) {
            const float edge = m.seam[c] + (l ? 0.5f : -0.5f) * m.gap[c];
            now[c] = (l ? m.border[1][c] - edge : edge - m.border[0][c]) / fr.ppmm;
            if (fresh) { lip_[l][c] = now[c]; lip_speed_[l][c] = 0.f; }
            lip_speed_[l][c] += ((now[c] - lip_[l][c]) / dt - lip_speed_[l][c]) * ease(4.f);
            speed[c] = lip_speed_[l][c];
        }
        soften(speed, kAcross, 8);
        for (int c = 0; c < kAcross; ++c)
            lip_[l][c] += (now[c] - lip_[l][c]) * ease(1.f + 0.4f * std::max(std::fabs(speed[c]) - 2.f, 0.f));
    }
    for (int c = 0; c < kAcross; ++c) {
        const float a = m.border[0][c] + lip_[0][c] * fr.ppmm, b = m.border[1][c] - lip_[1][c] * fr.ppmm;
        m.seam[c] = 0.5f * (a + b);
        m.gap[c] = std::max(b - a, 0.f);
    }

    // The upper lip's height while the mouth is shut, for when it is not.
    if (*std::max_element(m.gap, m.gap + kAcross) < 1.f * fr.ppmm)
        for (int c = 0; c < kAcross; ++c) rest_[c] += (lip_[0][c] - rest_[c]) * (1.f - std::exp(-dt / 0.5f));

    // Toward its corners a lip only thins.
    constexpr int kThin = kAcross * 3 / 10;
    for (int l = 0; l < 2; ++l) {
        float lip[kAcross];
        for (int c = 0; c < kAcross; ++c)
            lip[c] = std::max((l ? m.border[1][c] - m.seam[c] : m.seam[c] - m.border[0][c]) - 0.5f * m.gap[c], 0.f);
        for (int e = 0; e < 2; ++e) {
            auto in = [&](int k) -> float& { return lip[e ? kAcross - 1 - k : k]; };
            const float full = in(kThin);
            for (int k = kThin; k > 0; --k) {
                in(k - 1) = std::min(in(k - 1), in(k));
                if (l == 0) in(k - 1) = std::min(in(k - 1), full * std::pow((float)(k - 1) / (float)kThin, 0.65f));
            }
        }
        soften(lip, kAcross, l ? 6 : 2);                  // the upper lip has its bow
        for (int c = 0; c < kAcross; ++c) m.border[l][c] = m.seam[c] + (l ? 1.f : -1.f) * (0.5f * m.gap[c] + lip[c]);
    }

    auto keep = [&](float x, float y, int l, float to[3]) {
        float p[2];
        m.to_px(x, y, p);
        const float at = std::clamp(x / m.wide * 18.f, 0.f, 17.999f);
        const V3 v = lift(cam, p[0], p[1], vert(*f, kRing[1][l][(int)std::lround(at)]));
        to[0] = v.x; to[1] = v.y; to[2] = v.z;
    };
    for (int j = 0; j < kLipPts; ++j) {
        const float x = m.wide * lip_column(j), seam = interp(m.x, m.seam, kAcross, x), gap = 0.5f * interp(m.x, m.gap, kAcross, x);
        const bool end_point = j == 0 || j == kLipPts - 1;
        for (int l = 0; l < 2; ++l) {
            keep(x, end_point ? seam : interp(m.x, m.border[l], kAcross, x), l, f->lips.outer[l][j]);
            keep(x, end_point ? seam : seam + (l ? gap : -gap), l, f->lips.inner[l][j]);
        }
    }
    f->lips.measured = true;
    f->lips.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

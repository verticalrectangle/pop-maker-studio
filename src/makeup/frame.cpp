// frame.cpp — per-frame uniforms and geometry (see frame.h).
#include "frame.h"
#include "arkit_eyes.h"
#include "regions.h"   // head_topology
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace makeup {
namespace {

constexpr float kDeg = 3.14159265f / 180.f;

struct V2 { float x = 0.f, y = 0.f; };
struct V3 { float x = 0.f, y = 0.f, z = 0.f; };
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float length(V3 a) { return std::sqrt(dot(a, a)); }
inline V3 normalize(V3 a) { const float l = length(a); return l > 1e-12f ? a * (1.f / l) : a; }
inline V3 v3(const float* p) { return {p[0], p[1], p[2]}; }
inline float mix(float a, float b, float t) { return a + (b - a) * t; }
inline float step(float e0, float e1, float x) {   // smoothstep
    const float t = std::clamp((x - e0) / (e1 - e0), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}
template <class P> P catmull(P a, P b, P c, P d, float t);
template <> V3 catmull(V3 a, V3 b, V3 c, V3 d, float t) {
    return (b * 2.f + (c - a) * t + (a * 2.f - b * 5.f + c * 4.f - d) * (t * t)
            + (b * 3.f - a - c * 3.f + d) * (t * t * t)) * 0.5f;
}

// Column-major 4x4 (simd_float4x4 memory layout).
void mat4_mul(const float* a, const float* b, float* out) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            float acc = 0.f;
            for (int k = 0; k < 4; ++k) acc += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = acc;
        }
}
V3 mat4_dir(const float* m, V3 v) {
    return {m[0] * v.x + m[4] * v.y + m[8] * v.z,
            m[1] * v.x + m[5] * v.y + m[9] * v.z,
            m[2] * v.x + m[6] * v.y + m[10] * v.z};
}

struct Camera {
    float mvp[16];
    V3    origin;                  // camera center, anchor space
    float w, h, px_per_m1;         // px per meter at 1 m
    struct Px { float x, y, z, w; };   // px from the top left, ndc depth, clip w
    Px project(V3 p) const {
        const float cx = mvp[0] * p.x + mvp[4] * p.y + mvp[8] * p.z + mvp[12];
        const float cy = mvp[1] * p.x + mvp[5] * p.y + mvp[9] * p.z + mvp[13];
        const float cz = mvp[2] * p.x + mvp[6] * p.y + mvp[10] * p.z + mvp[14];
        const float cw = std::max(mvp[3] * p.x + mvp[7] * p.y + mvp[11] * p.z + mvp[15], 1e-4f);
        return {(cx / cw * 0.5f + 0.5f) * w, (0.5f - cy / cw * 0.5f) * h, cz / cw, cw};
    }
    float facing(V3 p, V3 n) const { return dot(normalize(origin - p), n); }
};

// Area-weighted vertex normals (k_arkit_tris winds counter-clockwise from the front).
void vertex_normals(const float (*v)[3], float (*n)[3]) {
    std::memset(n, 0, sizeof(float) * 3 * ARKIT_NPTS);
    for (const auto& t : k_arkit_tris) {
        const V3 a = v3(v[t[0]]), fn = cross(v3(v[t[1]]) - a, v3(v[t[2]]) - a);
        for (int k = 0; k < 3; ++k) { n[t[k]][0] += fn.x; n[t[k]][1] += fn.y; n[t[k]][2] += fn.z; }
    }
    for (int i = 0; i < ARKIT_NPTS; ++i) {
        const V3 u = normalize(v3(n[i]));
        n[i][0] = u.x; n[i][1] = u.y; n[i][2] = u.z;
    }
}

// ── Lash lines ───────────────────────────────────────────────────────────────
// Arc-length parameterized curve through rim vertices, outer (0) → inner (1).
struct Rim {
    V3 p[14];
    float s[14];
    int n = 0;
    void build(const int* ids, int count, const float (*v)[3]) {
        n = count;
        float acc = 0.f;
        for (int i = 0; i < n; ++i) {
            p[i] = v3(v[ids[i]]);
            if (i) acc += length(p[i] - p[i - 1]);
            s[i] = acc;
        }
        for (int i = 0; i < n; ++i) s[i] /= std::max(acc, 1e-9f);
    }
    V3 at(float t) const {
        t = std::clamp(t, 0.f, 1.f);
        int i = 0;
        while (i < n - 2 && s[i + 1] < t) ++i;
        const float f = std::clamp((t - s[i]) / std::max(s[i + 1] - s[i], 1e-9f), 0.f, 1.f);
        return catmull(p[std::max(i - 1, 0)], p[i], p[i + 1], p[std::min(i + 2, n - 1)], f);
    }
    V3 tangent(float t) const { return normalize(at(std::min(t + 0.03f, 1.f)) - at(std::max(t - 0.03f, 0.f))); }
};

struct Eye {
    Rim upper, lower;
    V3  center;
};

// The lid at rim parameter t. The normal points out of the eyeball: it turns
// with the lid, so lashes rise from an open lid and drop from a closed one, and
// it never depends on the rim's mesh normals, which tilt as the lid closes.
// `away` runs along the lid, away from the opening; it is oriented by the
// opposite rim, plus a fixed bias where the rims meet at the corners.
struct LidFrame { V3 p, n, tan, away; };
LidFrame lid_frame(const Eye& e, bool upper, float t) {
    const Rim& rim = upper ? e.upper : e.lower;
    LidFrame f;
    f.p = rim.at(t);
    f.tan = rim.tangent(t);
    f.n = normalize(f.p - e.center);
    f.away = normalize(cross(f.n, f.tan));
    const V3 ref = f.p - (upper ? e.lower : e.upper).at(t) + V3{0.f, upper ? 1e-3f : -1e-3f, 0.f};
    if (dot(f.away, ref) < 0.f) f.away = f.away * -1.f;
    return f;
}

// One control point of a stroke `width` m wide centered on c across `across`,
// measured on screen: a lid seen at a slant narrows its line.
Vec4 stroke_point(const Camera& cam, V3 c, V3 across, float width, V3 n, float opacity) {
    const Camera::Px a = cam.project(c + across * (0.5f * width)), b = cam.project(c - across * (0.5f * width));
    const float half = 0.5f * std::hypot(a.x - b.x, a.y - b.y);
    return {0.5f * (a.x + b.x), 0.5f * (a.y + b.y), half, opacity * step(-0.05f, 0.25f, cam.facing(c, n))};
}

// The point of the upper liner past the inner corner: toward the nose and a
// little down, tapering to nothing.
void inner_tip(const Camera& cam, const Eye& e, const Look& L, float w, Vec4* out) {
    const LidFrame f = lid_frame(e, true, 0.96f);
    const V3 axis = normalize(e.upper.p[e.upper.n - 1] - e.upper.p[0]);   // outer → inner corner
    const V3 dir = normalize(axis + V3{0.f, -0.35f, 0.f});
    for (int i = 0; i < 3; ++i) {
        const float s = 1.f - (float)i / 3.f, len = L.liner.inner_point_mm * 1e-3f;
        const V3 across = normalize(cross(f.n, dir));
        out[i] = stroke_point(cam, f.p + f.away * (0.35f * w) + dir * (len * s), across, w * (1.f - s), f.n,
                              len > 0.f ? 1.f : 0.f);
    }
}

// Where a wing at the look's angle points: along the temple, which falls away
// beside the eyeball.
struct Wing { V3 skin_n, axis, dir; };
Wing wing_of(const Eye& e, V3 lid_n, const Look& L) {
    Wing w;
    w.axis = normalize(e.upper.p[0] - e.upper.p[e.upper.n - 1]);          // inner → outer corner
    w.skin_n = normalize(lid_n + V3{0.f, 0.f, 0.6f});
    const V3 d = w.axis * std::cos(L.liner.wing_angle * kDeg) + V3{0.f, std::sin(L.liner.wing_angle * kDeg), 0.f};
    w.dir = normalize(d - w.skin_n * dot(d, w.skin_n));
    return w;
}

// Upper liner: along the lash line from the inner corner to just short of the
// outer one (where the rim turns down into the lower lid), its lower edge a
// hair below the lash roots; then a wing that leaves in the lash line's own
// direction and bends to the look's angle — one stroke, so they never cross.
void upper_stroke(const Camera& cam, const Eye& e, const Look& L, Vec4 (&out)[kStrokePts]) {
    constexpr int kTip = 3, kLine = 13, kWing = kStrokePts - kTip - kLine;
    constexpr float kEnd = 0.1f, kOverlap = 0.15e-3f;
    const float w_in = L.liner.inner_mm * 1e-3f, w_out = L.liner.outer_mm * 1e-3f;
    // A drawn point keeps the ink on through the inner corner; without one it fades out.
    const float pointed = step(0.f, 1.5f, L.liner.inner_point_mm);
    auto width = [&](float t) {
        return mix(w_out, w_in, step(0.1f, 0.95f, t)) * (1.f - 0.75f * (1.f - pointed) * step(0.8f, 1.f, t)) + kOverlap;
    };
    LidFrame f;
    for (int i = 0; i < kLine; ++i) {
        const float t = 0.96f - (0.96f - kEnd) * (float)i / (float)(kLine - 1);
        f = lid_frame(e, true, t);
        const float w = width(t);
        out[kTip + i] = stroke_point(cam, f.p + f.away * (0.5f * w - kOverlap + L.liner.offset_mm * 1e-3f),
                              f.away, w, f.n, 1.f - (1.f - pointed) * step(0.72f, 0.96f, t));
    }
    inner_tip(cam, e, L, width(0.96f), out);
    const float w0 = width(kEnd), len = std::max(L.liner.wing_mm * 1e-3f, 1.2e-3f);
    const V3 a = f.p + f.away * (0.5f * w0 - kOverlap + L.liner.offset_mm * 1e-3f);
    const Wing wing = wing_of(e, f.n, L);
    const V3 skin_n = wing.skin_n, dir = wing.dir;
    V3 lead = f.tan * -1.f + wing.axis;
    lead = normalize(lead - skin_n * dot(lead, skin_n));
    const V3 c = a + lead * (0.4f * len), tip = a + dir * len;
    for (int j = 1; j <= kWing; ++j) {
        const float s = (float)j / (float)kWing;
        const V3 q = a * ((1.f - s) * (1.f - s)) + c * (2.f * (1.f - s) * s) + tip * (s * s);
        const V3 along = normalize((c - a) * (1.f - s) + (tip - c) * s);
        out[kTip + kLine - 1 + j] = stroke_point(cam, q, cross(skin_n, along), w0 * std::pow(1.f - s, 0.8f), skin_n,
                                          1.f - 0.35f * s * s);
    }
}

void lower_strokes(const Camera& cam, const Eye& e, const Look& L, Vec4 (&lower)[kLowerPts],
                   Vec4 (&water)[kLowerPts]) {
    for (int i = 0; i < kLowerPts; ++i) {
        const float k = (float)i / (float)(kLowerPts - 1);
        {
            const float t = 0.03f + 0.82f * k, w = L.liner.lower_mm * 1e-3f * (1.f - 0.55f * k);
            const LidFrame f = lid_frame(e, false, t);
            lower[i] = stroke_point(cam, f.p + f.away * (0.35f * w), f.away, w, f.n, 1.f - step(0.55f, 1.f, k));
        }
        {
            const float t = 0.08f + 0.8f * k;
            const LidFrame f = lid_frame(e, false, t);
            const float open = length(e.upper.at(t) - f.p);
            water[i] = stroke_point(cam, f.p - f.away * 0.35e-3f, f.away, 0.75e-3f, f.n,
                                    step(1.5e-3f, 4e-3f, open) * step(0.f, 0.1f, k) * (1.f - step(0.85f, 1.f, k)));
        }
    }
}

// ── Lashes ───────────────────────────────────────────────────────────────────
uint32_t hash_u32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
    return x;
}
float rnd(uint32_t seed) { return (float)(hash_u32(seed) & 0xffffff) / 16777215.f; }
float rnd2(uint32_t seed) { return rnd(seed) * 2.f - 1.f; }

struct LashRow {
    int   count, clumps;
    float len_outer, len_inner;    // m
    float root;                    // m
    float lift, curl, flare;       // rad
    float wisp, clump, t0, t1;
    V3    wing;                    // the outermost lashes lean along a drawn wing …
    float lean;                    // … this much, or two wings would show
};

constexpr int kSeg = 7;

// Strands of one row of one eye. Each leaves the lash line along the lid's
// normal, dips a little, and curls toward the lid; the row fans from the nose
// to the temple and gathers into loose clusters. Lengths, angles and gaps vary
// the way mascaraed lashes do — an even comb reads as a sticker.
void lash_row(std::vector<FlatVertex>& out, const Camera& cam, const Eye& e, bool upper,
              const LashRow& R, float lens, float flip, uint32_t seed) {
    struct Strand { V3 p[kSeg + 1]; float w, shade; int clump; };
    static thread_local std::vector<Strand> strands;
    static thread_local std::vector<V3> tips;
    static thread_local std::vector<int> members;
    strands.clear();
    tips.assign((size_t)R.clumps, V3{});
    members.assign((size_t)R.clumps, 0);
    for (int i = 0; i < R.count; ++i) {
        const uint32_t sd = seed * 977u + (uint32_t)i * 7919u;
        const float k = std::clamp(((float)i + 0.5f + 0.75f * rnd2(sd)) / (float)R.count, 0.f, 1.f);
        const float t = mix(R.t0, R.t1, k);
        const LidFrame f = lid_frame(e, upper, t);
        const int ci = std::min((int)(k * (float)R.clumps), R.clumps - 1);
        const uint32_t cs = seed * 31u + (uint32_t)ci * 104729u;
        // Longest a third in from the outer corner.
        float len = mix(R.len_outer, R.len_inner, step(0.25f, 1.f, t)) * (0.72f + 0.28f * step(0.f, 0.28f, t));
        len *= (1.f + R.wisp * (0.75f * rnd2(cs) + 0.35f * rnd2(sd + 1u))) * (0.92f + 0.16f * rnd(sd + 5u));
        if (rnd(sd + 6u) < 0.18f) len *= 0.55f;               // new growth
        const float lean = R.lean * step(0.3f, 0.02f, t);
        len *= 1.f - 0.3f * lean;
        const float lift = R.lift + 0.12f * rnd2(sd + 2u), curl = R.curl * (0.85f + 0.3f * rnd(sd + 7u));
        const float fan = mix(R.flare + 0.12f, -0.28f, std::pow(t, 0.75f)) + 0.1f * rnd2(sd + 4u);
        Strand S;
        S.clump = ci;
        S.w = R.root * (0.65f + 0.7f * rnd(sd + 3u)) * (1.f - 0.45f * step(0.6f, 1.f, t));
        S.shade = rnd(sd + 8u);
        S.p[0] = f.p + f.n * 3e-4f + f.away * (0.25e-3f * rnd(sd + 9u));   // off the skin: no z-fight
        for (int j = 1; j <= kSeg; ++j) {
            const float s = ((float)j - 0.5f) / (float)kSeg;
            const float ang = lift + curl * std::pow(s, 1.25f);
            V3 d = f.n * std::cos(ang) + f.away * std::sin(ang);
            d = normalize(d - f.tan * std::tan(fan * (0.6f + 0.6f * s)));
            if (lean > 0.f) d = normalize(d * (1.f - lean) + (R.wing + f.n * (0.35f * (1.f - s))) * lean);
            S.p[j] = S.p[j - 1] + d * (len / (float)kSeg);
        }
        tips[(size_t)ci] = tips[(size_t)ci] + S.p[kSeg];
        ++members[(size_t)ci];
        strands.push_back(S);
    }
    for (Strand& S : strands) {
        const V3 tip = tips[(size_t)S.clump] * (1.f / (float)members[(size_t)S.clump]);
        const V3 pull = (tip - S.p[kSeg]) * R.clump;
        for (int j = 1; j <= kSeg; ++j) {
            const float s = (float)j / (float)kSeg;
            S.p[j] = S.p[j] + pull * (s * s);
        }
    }
    // Screen-space ribbons. A hair thinner than the lens can resolve keeps its
    // drawn width and loses opacity instead, so it darkens by its true area.
    for (const Strand& S : strands) {
        Camera::Px q[kSeg + 1];
        for (int j = 0; j <= kSeg; ++j) q[j] = cam.project(S.p[j]);
        FlatVertex v[kSeg + 1][2];
        for (int j = 0; j <= kSeg; ++j) {
            const auto &a = q[std::max(j - 1, 0)], &b = q[std::min(j + 1, kSeg)];
            float dx = b.x - a.x, dy = b.y - a.y;
            const float dl = std::hypot(dx, dy);
            if (dl > 1e-4f) { dx /= dl; dy /= dl; } else { dx = 0.f; dy = 1.f; }
            const float s = (float)j / (float)kSeg;
            const float half = 0.5f * S.w * (1.f - 0.85f * std::pow(s, 1.6f)) * cam.px_per_m1 / q[j].w;
            const float core = std::max(half, 0.55f * lens), draw = core + lens + 0.5f;
            const float opacity = std::min(1.25f * half / core, 1.f) * (1.f - 0.4f * s * s * s);
            for (int side = 0; side < 2; ++side) {
                const float o = side ? draw : -draw;
                const float x = q[j].x - dy * o, y = q[j].y + dx * o;
                v[j][side] = {{x / cam.w * 2.f - 1.f, (1.f - y / cam.h * 2.f) * flip, q[j].z, 1.f},
                              {o, core, opacity, 0.5f * s + 0.35f * S.shade}};
            }
        }
        for (int j = 0; j < kSeg; ++j)
            for (const FlatVertex* p : {&v[j][0], &v[j][1], &v[j + 1][0], &v[j + 1][0], &v[j][1], &v[j + 1][1]})
                out.push_back(*p);
    }
}

// ── Lips ─────────────────────────────────────────────────────────────────────
// A mesh loop resampled by arc length into the columns ARKitLips uses.
void loop_line(const std::vector<int>& ids, const float (*pos)[3], V3 (&out)[kLipPts]) {
    std::vector<float> s(ids.size(), 0.f);
    for (size_t i = 1; i < ids.size(); ++i) s[i] = s[i - 1] + length(v3(pos[ids[i]]) - v3(pos[ids[i - 1]]));
    size_t i = 0;
    for (int j = 0; j < kLipPts; ++j) {
        const float at = s.back() * lip_column(j);
        while (i + 2 < ids.size() && s[i + 1] < at) ++i;
        const float t = std::clamp((at - s[i]) / std::max(s[i + 1] - s[i], 1e-9f), 0.f, 1.f);
        out[j] = v3(pos[ids[i]]) * (1.f - t) + v3(pos[ids[i + 1]]) * t;
    }
}

Vec4 rgbw(Rgb c, float w) { return {c.r, c.g, c.b, w}; }

}  // namespace

// One-euro filter on the anchor-space vertices: ARKit's per-vertex noise
// shimmers at high-contrast liner and lip edges. Sub-millimetre jitter smooths
// hard, real blinks pass; head motion lives in the transform and is never
// smoothed.
void FrameBuilder::filter(float (*v)[3], double t) {
    const float dt = (float)(t - last_);
    const bool restart = last_ < 0.0 || !(dt > 0.f) || dt >= 0.1f;
    if (t == last_) { std::memcpy(v, flt_, sizeof(flt_)); return; }   // the same frame, redrawn
    last_ = t;
    bool bad = false;
    if (!restart) {
        const float fs = 1.f / std::max(dt, 1e-3f);
        constexpr float kMinCut = 1.2f, kBeta = 240.f, kVelCut = 8.f;
        const float av = 1.f / (1.f + fs / (6.2832f * kVelCut));
        for (int i = 0; i < ARKIT_NPTS; ++i)
            for (int c = 0; c < 3; ++c) {
                vel_[i][c] += av * ((v[i][c] - flt_[i][c]) * fs - vel_[i][c]);
                const float cut = kMinCut + kBeta * std::fabs(vel_[i][c]);
                flt_[i][c] += (v[i][c] - flt_[i][c]) / (1.f + fs / (6.2832f * cut));
                bad |= !std::isfinite(flt_[i][c]);
            }
    }
    if (restart || bad) {
        std::memcpy(flt_, v, sizeof(flt_));
        std::memset(vel_, 0, sizeof(vel_));
        return;
    }
    std::memcpy(v, flt_, sizeof(flt_));
}

// The share of this picture in the filtered mean colors (mean.frag). After a gap
// the light may be another one: start from the picture alone.
float FrameBuilder::mean_follow(double t) const {
    constexpr double kGap = 0.3, kSettle = 0.25;
    const double dt = t - last_;
    return last_ < 0.0 || !(dt >= 0.0) || dt > kGap ? 1.f : (float)(1.0 - std::exp(-dt / kSettle));
}

void FrameBuilder::build(const ARKitFace3D& f, const Look& L, const RenderOptions& opt, FrameTarget target) {
    std::memcpy(pos, f.verts, sizeof(pos));
    const float follow = opt.still ? 1.f : mean_follow(opt.time_s);
    if (opt.still) last_ = -1.0;
    else filter(pos, opt.time_s);
    vertex_normals(pos, nrm);

    const float W = (float)target.w, H = (float)target.h;
    const float amount = std::clamp(opt.amount, 0.f, 2.f), flip = target.y_down ? -1.f : 1.f;
    Camera cam;
    mat4_mul(f.view, f.model, u.mv);
    mat4_mul(f.proj, u.mv, cam.mvp);
    cam.w = W; cam.h = H;
    cam.px_per_m1 = f.proj[5] * H * 0.5f;
    const V3 t = {u.mv[12], u.mv[13], u.mv[14]};
    cam.origin = {-(u.mv[0] * t.x + u.mv[1] * t.y + u.mv[2] * t.z),
                  -(u.mv[4] * t.x + u.mv[5] * t.y + u.mv[6] * t.z),
                  -(u.mv[8] * t.x + u.mv[9] * t.y + u.mv[10] * t.z)};
    std::memcpy(u.mvp, cam.mvp, sizeof(u.mvp));
    if (target.y_down) for (int c = 0; c < 4; ++c) u.mvp[c * 4 + 1] *= -1.f;

    // ── Scene ──
    const float ppmm = cam.px_per_m1 / std::max(-u.mv[14], 0.05f) * 1e-3f;
    const float lens = std::max(0.95f * H / 1440.f, 0.6f);
    skin_sigma_px = L.base.smooth_mm * ppmm * 0.5f;
    wide_sigma_px = 8.f * ppmm * 0.125f;
    u.target = {W, H, 1.f / W, 1.f / H};
    u.scale = {ppmm, amount, std::min(amount, 1.f), opt.split >= 0.f ? opt.split * W : -1e9f};
    u.ref = {kRefSkin[0], kRefSkin[1], kRefSkin[2], kRefLuma};
    // ARKit's light direction is world space and points the way light travels.
    V3 light = {0.25f, 0.55f, 0.80f};
    float gain = 0.8f;
    if (f.light.directional) {
        light = mat4_dir(f.view, v3(f.light.dir)) * -1.f;
        gain = std::clamp(f.light.intensity / 1000.f, 0.25f, 1.5f);
    }
    light = normalize(light);
    u.light_dir = {light.x, light.y, light.z, gain};
    u.lens = {lens, f.blur_px > 0.f ? std::max(f.blur_px * H / (float)std::max(f.h, 1), 0.6f) : lens, follow, 0.f};
    const Camera::Px d0 = cam.project({0.f, 0.f, 0.05f}), d1 = cam.project({0.f, -0.01f, 0.05f});
    u.down = {(d1.x - d0.x) * 0.1f, (d1.y - d0.y) * 0.1f, 0.f, opt.overlay ? 1.f : 0.f};

    // ── Products ──
    u.base = {L.base.coverage, L.base.even, L.base.smooth, L.base.lift};
    u.base2 = {L.base.concealer, L.base.brighten, L.base.finish, 0.f};
    u.contour = rgbw(L.contour.color, L.contour.amount);
    u.bronzer = rgbw(L.contour.bronzer_color, L.contour.bronzer);
    u.blush = rgbw(L.blush.color, L.blush.amount);
    u.freckle = rgbw(L.freckles.color, L.freckles.amount);
    u.opacity = {0.2f, 0.15f, L.blush.opacity, 0.1f};
    u.highlight = rgbw(L.highlight.color, L.highlight.amount);
    u.highlight2 = {L.highlight.roughness, L.highlight.sheen, 0.f, 0.f};
    for (int z = 0; z < kShadowZones; ++z) {
        const ShadowZone& s = L.shadow.zone[z];
        u.shadow[z] = rgbw(s.color, L.shadow.amount * s.amount);
        static const float kFx[4][3] = {{0.f, 0.f, 0.3f}, {0.35f, 0.f, 0.3f}, {1.f, 0.5f, 0.28f}, {0.5f, 2.f, 0.36f}};
        const float* fx = kFx[(int)s.finish];
        u.shadow_fx[z] = {fx[0], fx[1] * L.shadow.sparkle, fx[2], L.shadow.opacity};
    }
    u.brow = rgbw(L.brows.color, L.brows.amount);
    u.brow2 = {L.brows.tint, L.brows.reach_mm, f.brows.measured ? 1.f : 0.f, 0.f};
    u.ink = rgbw(L.liner.color, L.liner.amount);
    u.ink2 = {L.liner.softness, L.liner.lower, 0.f, 0.f};
    u.water = rgbw(L.liner.waterline_color, L.liner.waterline);
    u.lip = rgbw(L.lips.color, L.lips.amount);
    u.lip_liner = rgbw(L.lips.liner_color, L.lips.liner);
    u.lip_center = rgbw(L.lips.ombre_color, L.lips.ombre);
    u.lip2 = {L.lips.blur, L.lips.overline_mm, L.lips.liner_mm, L.lips.shine};
    u.lip3 = {L.lips.roughness, L.lips.match, L.lips.smooth, (float)std::min((int)L.lips.finish, 2)};
    u.lash = rgbw(L.lashes.color, 0.f);

    // ── Eyes ──
    flat.clear();
    auto quad = [&](float x0, float y0, float x1, float y1, float tag) {
        const float X[2] = {x0 / W * 2.f - 1.f, x1 / W * 2.f - 1.f};
        const float Y[2] = {(1.f - y0 / H * 2.f) * flip, (1.f - y1 / H * 2.f) * flip};
        for (const auto& c : {V2{0, 0}, V2{1, 0}, V2{0, 1}, V2{0, 1}, V2{1, 0}, V2{1, 1}})
            flat.push_back({{X[(int)c.x], Y[(int)c.y], 0.f, 1.f}, {tag, 0.f, 0.f, 0.f}});
    };
    Eye eye[2];
    const bool liner = L.liner.amount > 0.f || L.liner.lower > 0.f || L.liner.waterline > 0.f || opt.overlay;
    for (int e = 0; e < 2; ++e) {
        eye[e].upper.build(kArkitUpper[e], 12, pos);
        eye[e].lower.build(kArkitLower[e], 14, pos);
        float c[3];
        arkit_eye_center(f, e, c);
        eye[e].center = v3(c);
        upper_stroke(cam, eye[e], L, u.stroke[e]);
        lower_strokes(cam, eye[e], L, u.lower[e], u.waterline[e]);
        if (!liner) continue;
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        auto grow = [&](const Vec4* p, int n) {
            for (int i = 0; i < n; ++i) {
                x0 = std::min(x0, p[i].x - p[i].z); x1 = std::max(x1, p[i].x + p[i].z);
                y0 = std::min(y0, p[i].y - p[i].z); y1 = std::max(y1, p[i].y + p[i].z);
            }
        };
        grow(u.stroke[e], kStrokePts);
        grow(u.lower[e], kLowerPts);
        grow(u.waterline[e], kLowerPts);
        const float m = 2.f * lens + 2.5f * L.liner.softness * ppmm + 1.f;
        quad(x0 - m, y0 - m, x1 + m, y1 + m, (float)e);
    }
    eyes = {0, (int)flat.size()};

    if (L.lashes.amount > 0.f && !opt.overlay) {
        const auto& a = L.lashes;
        LashRow up = {(int)std::lround(mix(45.f, 190.f, a.density)), (int)std::lround(mix(16.f, 34.f, a.density)),
                            a.length_mm * 1e-3f, a.length_mm * a.inner_ratio * 1e-3f, a.thickness_mm * 1e-3f,
                            -8.f * kDeg, (a.curl + 18.f) * kDeg, a.flare, a.wisp, a.clump, 0.01f, 0.95f, {}, 0.f};
        const float lo = a.lower;
        const LashRow low = {(int)std::lround(mix(0.f, 70.f, lo)), (int)std::lround(mix(4.f, 16.f, lo)),
                             a.lower_mm * 1e-3f, a.lower_mm * 0.55e-3f, a.thickness_mm * 0.5e-3f,
                             22.f * kDeg, 14.f * kDeg, 0.6f * a.flare, 0.5f, 0.5f, 0.04f, 0.78f, {}, 0.f};
        for (int e = 0; e < 2; ++e) {
            lash_row(flat, cam, eye[e], false, low, lens, flip, 21u + (uint32_t)e);
            up.wing = wing_of(eye[e], lid_frame(eye[e], true, 0.1f).n, L).dir;
            up.lean = 0.85f * step(1.5f, 5.f, L.liner.wing_mm) * std::min(L.liner.amount, 1.f);
            lash_row(flat, cam, eye[e], true, up, lens, flip, 11u + (uint32_t)e);
        }
        u.lash.w = a.amount * std::min(amount, 1.f);
    }
    lashes = {eyes.count, (int)flat.size() - eyes.count};

    // ── Brows ──
    for (int s = 0; s < 2; ++s) {
        V3 mid[kBrowPts];
        float half[kBrowPts];
        for (int j = 0; j < kBrowPts; ++j) {
            const Camera::Px a = cam.project(v3(f.brows.line[s][0][j])), b = cam.project(v3(f.brows.line[s][1][j]));
            mid[j] = {0.5f * (a.x + b.x), 0.5f * (a.y + b.y), 0.f};
            half[j] = 0.5f * std::hypot(a.x - b.x, a.y - b.y);
        }
        // The net's outline stops short of the tail's last hairs.
        const int tail = s == 0 ? 0 : kBrowPts - 1, in = s == 0 ? 1 : kBrowPts - 2;
        mid[tail] = mid[tail] + normalize(mid[tail] - mid[in]) * (4.f * ppmm);
        half[tail] *= 0.8f;
        for (int j = 0; j < kBrowPts; ++j) u.brow_line[s][j] = {mid[j].x, mid[j].y, half[j], 0.f};
    }

    // ── Lips: the measured contour; ARKit's mouth loops without one. ──
    V3 outer[2][kLipPts], inner[2][kLipPts];
    for (int l = 0; l < 2; ++l) {
        if (f.lips.measured) {
            for (int j = 0; j < kLipPts; ++j) {
                outer[l][j] = v3(f.lips.outer[l][j]);
                inner[l][j] = v3(f.lips.inner[l][j]);
            }
        } else {
            const HeadTopology& T = head_topology();
            loop_line((l == 0 ? T.upper_lip : T.lower_lip)[1], pos, outer[l]);
            loop_line((l == 0 ? T.upper_lip : T.lower_lip)[0], pos, inner[l]);
        }
    }
    // Vermilion thins to nothing at the corners, and a border seen at a slant is
    // a guess: whatever measured the lips, doubt takes paint away.
    auto seam = [&](int j) { return (inner[0][j] + inner[1][j]) * 0.5f; };
    float open = 0.f;
    for (int j = 1; j < kLipPts; ++j) open = std::max(open, std::hypot(inner[1][j].x - inner[0][j].x, inner[1][j].y - inner[0][j].y) * 1e3f);
    const Camera::Px m0 = cam.project(seam(0)), m1 = cam.project(seam(kLipPts - 1));
    const float mouth_w = std::max(std::hypot(m1.x - m0.x, m1.y - m0.y), 1e-3f);
    const float mouth_x = (m1.x - m0.x) / mouth_w, mouth_y = (m1.y - m0.y) / mouth_w;
    MouthRuler ruler;
    for (int i = 0; i < 17; ++i) {
        const float *p = pos[kArkitMouthUpper[i]];
        const Camera::Px q = cam.project(v3(p));
        ruler.set(i, (q.x - m0.x) * mouth_x + (q.y - m0.y) * mouth_y, p, pos[kArkitMouthUpper[i ? i - 1 : 0]]);
    }
    float along[kLipPts];
    for (int j = 0; j < kLipPts; ++j) {
        const Camera::Px q = cam.project(seam(j));
        along[j] = ruler.at((q.x - m0.x) * mouth_x + (q.y - m0.y) * mouth_y) - ruler.at(0.f);
    }
    for (int j = 0; j < kLipPts; ++j) {
        const float in = std::min(along[j], along[kLipPts - 1] - along[j]);
        const float turn = lip_turn(seam(j).x);
        const float slant = step(-0.15f, 0.3f, cam.facing(seam(j), {std::sin(turn), 0.f, std::cos(turn)}));
        // The reach is square to the seam; columns cut a steep one at a slant.
        const Camera::Px s0 = cam.project(seam(std::max(j - 1, 0))), s1 = cam.project(seam(std::min(j + 1, kLipPts - 1)));
        const float run = (s1.x - s0.x) * mouth_x + (s1.y - s0.y) * mouth_y, rise = (s1.y - s0.y) * mouth_x - (s1.x - s0.x) * mouth_y;
        const float oblique = std::min(std::hypot(run, rise) / std::max(std::fabs(run), 1e-3f), 2.f);
        for (int l = 0; l < 2; ++l) {
            Camera::Px o = cam.project(outer[l][j]);
            const Camera::Px n = cam.project(inner[l][j]);
            const float mm = std::hypot(o.x - n.x, o.y - n.y) / ppmm;
            // Rounded where the two meet, so the border does not break there.
            const float has = mm * (0.55f + 0.45f * slant), may = lip_reach_mm(l == 0, in, open) * oblique;
            const float keep = std::clamp(0.5f * (has + may - std::sqrt((has - may) * (has - may) + 0.5f)), 0.f, mm) / std::max(mm, 1e-3f);
            o.x = n.x + (o.x - n.x) * keep;
            o.y = n.y + (o.y - n.y) * keep;
            const int k = l * kLipSide + (l ? kLipSide - 1 - j : j);
            // z: how much product holds here; w: mm along the lip, for its unevenness.
            u.lip_outer[k] = {o.x, o.y, step(0.2f, 4.5f, in) * (0.8f + 0.2f * slant), along[j] + (l ? 100.f : 0.f)};
            u.lip_inner[k] = {n.x, n.y, 0.f, 0.f};
        }
    }
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
    for (const Vec4& p : u.lip_outer) {
        bx0 = std::min(bx0, p.x); bx1 = std::max(bx1, p.x);
        by0 = std::min(by0, p.y); by1 = std::max(by1, p.y);
    }
    const float m = (std::max(L.lips.overline_mm, 0.f) + 3.f) * ppmm + 2.f;
    u.lip_box = {bx0 - m, by0 - m, bx1 + m, by1 + m};
    const V3 mouth = normalize(mat4_dir(u.mv, {0.f, 0.f, 1.f}));
    u.lip_nrm = {mouth.x, mouth.y, mouth.z, 0.f};
    const int first = (int)flat.size();
    if (L.lips.amount > 0.f || L.lips.liner > 0.f || open > 0.8f || opt.overlay) quad(u.lip_box.x, u.lip_box.y, u.lip_box.z, u.lip_box.w, 0.f);
    lips = {first, (int)flat.size() - first};
}

}  // namespace makeup

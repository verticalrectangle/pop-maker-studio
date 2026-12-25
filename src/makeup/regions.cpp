// regions.cpp — placement masks on the canonical head (see regions.h).
//
// Millimetres throughout: +x the person's left, +y up, +z out of the face.
// Everything that depends only on the head — texel positions, distances to the
// lash lines and the mesh edge — is measured once; a bake then evaluates a few
// polynomials per covered texel.
#include "regions.h"
#include "generated/arkit_canonical.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace makeup {
namespace {

struct V3 { float x = 0.f, y = 0.f, z = 0.f; };
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float len(V3 a) { return std::sqrt(dot(a, a)); }
inline V3 canon(int i) { return {k_arkit_canonical[i][0], k_arkit_canonical[i][1], k_arkit_canonical[i][2]}; }

inline float step(float e0, float e1, float x) {   // smoothstep
    const float t = std::clamp((x - e0) / (e1 - e0), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}
// exp(-r²/2σ²) with compact support; r2 already divided by σ².
inline float bump(float r2) {
    const float t = std::max(1.f - r2 * 0.125f, 0.f);
    return t * t * t * t;
}
inline float unite(float a, float b) { return a + b - a * b; }

struct Closest { float d, t, side; };   // distance; 0..1 along the line; + above it
Closest closest(V3 p, const std::vector<V3>& line) {
    static thread_local std::vector<float> cum;
    cum.assign(line.size(), 0.f);
    for (size_t k = 1; k < line.size(); ++k) cum[k] = cum[k - 1] + len(line[k] - line[k - 1]);
    Closest best{1e9f, 0.f, 0.f};
    for (size_t k = 0; k + 1 < line.size(); ++k) {
        const V3 e = line[k + 1] - line[k];
        const float t = std::clamp(dot(p - line[k], e) / dot(e, e), 0.f, 1.f);
        const V3 q = line[k] + e * t;
        const float d = len(p - q);
        if (d >= best.d) continue;
        const V3 up = e.x < 0.f ? V3{e.y, -e.x, 0.f} : V3{-e.y, e.x, 0.f};   // frontal-plane normal, upward
        best = {d, (cum[k] + (cum[k + 1] - cum[k]) * t) / cum.back(), dot(p - q, up) / std::max(len(up), 1e-6f)};
    }
    return best;
}

// ── Topology ─────────────────────────────────────────────────────────────────
using Edges = std::map<std::pair<int, int>, int>;

std::vector<int> walk_ring(const std::map<int, std::vector<int>>& adj, int start) {
    std::vector<int> ring = {start};
    std::set<int> seen = {start};
    for (int cur = start;;) {
        int next = -1;
        for (int n : adj.at(cur)) if (!seen.count(n)) { next = n; break; }
        if (next < 0) return ring;
        ring.push_back(next);
        seen.insert(next);
        cur = next;
    }
}

// A closed loop around the mouth, split at its corners into upper and lower
// paths running right (−x) → left.
void split_loop(const std::vector<int>& ring, std::vector<int>& upper, std::vector<int>& lower) {
    const int n = (int)ring.size();
    int r = 0, l = 0;
    for (int i = 0; i < n; ++i) {
        if (canon(ring[(size_t)i]).x < canon(ring[(size_t)r]).x) r = i;
        if (canon(ring[(size_t)i]).x > canon(ring[(size_t)l]).x) l = i;
    }
    std::vector<int> a, b;
    for (int i = r;; i = (i + 1) % n) { a.push_back(ring[(size_t)i]); if (i == l) break; }
    for (int i = r;; i = (i + n - 1) % n) { b.push_back(ring[(size_t)i]); if (i == l) break; }
    auto height = [](const std::vector<int>& p) {
        float y = 0.f;
        for (int i : p) y += canon(i).y;
        return y / (float)p.size();
    };
    const bool a_up = height(a) > height(b);
    upper = a_up ? a : b;
    lower = a_up ? b : a;
}

HeadTopology build_topology() {
    Edges edges;
    std::vector<std::set<int>> nbr(ARKIT_NPTS);
    for (const auto& t : k_arkit_tris)
        for (int k = 0; k < 3; ++k) {
            const int a = t[k], b = t[(k + 1) % 3];
            ++edges[{std::min(a, b), std::max(a, b)}];
            nbr[(size_t)a].insert(b);
            nbr[(size_t)b].insert(a);
        }
    std::map<int, std::vector<int>> open;
    for (const auto& [e, n] : edges)
        if (n == 1) { open[e.first].push_back(e.second); open[e.second].push_back(e.first); }
    HeadTopology T;
    std::vector<int> mouth;
    std::set<int> done;
    for (const auto& [v, _] : open) {
        if (done.count(v)) continue;
        std::vector<int> ring = walk_ring(open, v);
        done.insert(ring.begin(), ring.end());
        if (ring.size() == 36) mouth = ring;            // the eye holes have 24
        else if (ring.size() > T.outline.size() && ring.size() != 24) T.outline = ring;
    }
    // Rings around the opening share its 36-vertex layout: ring k is every
    // vertex k edges out. The third one traces the vermilion border.
    std::vector<int> level(ARKIT_NPTS, -1), front = mouth;
    for (int v : mouth) level[(size_t)v] = 0;
    for (int k = 1; k <= 3; ++k) {
        std::vector<int> next;
        for (int v : front)
            for (int n : nbr[(size_t)v])
                if (level[(size_t)n] < 0) { level[(size_t)n] = k; next.push_back(n); }
        front = next;
    }
    std::map<int, std::vector<int>> loop;
    for (int v : front)
        for (int n : nbr[(size_t)v]) if (level[(size_t)n] == 3) loop[v].push_back(n);
    split_loop(mouth, T.upper_lip[0], T.lower_lip[0]);
    split_loop(walk_ring(loop, front.front()), T.upper_lip[1], T.lower_lip[1]);
    return T;
}

// ── Texels ───────────────────────────────────────────────────────────────────
struct Texel {
    int   at;                      // y · size + x
    V3    p;
    float front;                   // normal z
    float edge;                    // mm to the mesh boundary
    float above, t_up, d_up;       // upper lash line: height over it, 0 outer → 1 inner, distance
    float below, t_lo, d_lo;       // lower lash line, + below it
    float past;                    // mm sideways beyond the outer corner
};

struct Canvas {
    std::vector<Texel> tx;
    std::vector<int> all, eyes, cheeks, lower_face;   // indices into tx, by what they cover
    std::vector<std::pair<int, int>> pad;      // texel outside the mesh ← nearest covered one
    V3 inner_corner{}, outer_corner{};         // person's left eye
    float nose_tip_y = 0.f;
};

Canvas build_canvas(int S) {
    Canvas C;
    const auto& T = head_topology();
    std::vector<V3> outline;
    for (int v : T.outline) outline.push_back(canon(v));
    outline.push_back(outline.front());
    std::vector<float> edge(ARKIT_NPTS);
    std::vector<V3> nrm(ARKIT_NPTS);
    for (int i = 0; i < ARKIT_NPTS; ++i) edge[(size_t)i] = closest(canon(i), outline).d;
    for (const auto& t : k_arkit_tris) {
        const V3 n = cross(canon(t[1]) - canon(t[0]), canon(t[2]) - canon(t[0]));
        for (int k = 0; k < 3; ++k) nrm[t[k]] = nrm[t[k]] + n;
    }
    std::vector<V3> upper, lower;              // the left eye; the head is symmetric
    for (int v : kArkitUpper[1]) upper.push_back(canon(v));
    for (int v : kArkitLower[1]) lower.push_back(canon(v));
    C.outer_corner = upper.front();
    C.inner_corner = upper.back();
    float tip_z = -1e9f;
    for (int i = 0; i < ARKIT_NPTS; ++i)
        if (canon(i).z > tip_z) { tip_z = canon(i).z; C.nose_tip_y = canon(i).y; }

    std::vector<int> owner((size_t)S * S, -1);
    for (const auto& t : k_arkit_tris) {
        float u[3], v[3];
        for (int k = 0; k < 3; ++k) {          // texel-center space
            u[k] = k_arkit_uv[t[k]][0] * (float)S - 0.5f;
            v[k] = k_arkit_uv[t[k]][1] * (float)S - 0.5f;
        }
        const float det = (u[1] - u[0]) * (v[2] - v[0]) - (u[2] - u[0]) * (v[1] - v[0]);
        if (std::fabs(det) < 1e-9f) continue;
        const int x0 = std::max((int)std::floor(std::min({u[0], u[1], u[2]})), 0);
        const int x1 = std::min((int)std::ceil(std::max({u[0], u[1], u[2]})), S - 1);
        const int y0 = std::max((int)std::floor(std::min({v[0], v[1], v[2]})), 0);
        const int y1 = std::min((int)std::ceil(std::max({v[0], v[1], v[2]})), S - 1);
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const float fx = (float)x, fy = (float)y;
                const float b1 = ((fx - u[0]) * (v[2] - v[0]) - (u[2] - u[0]) * (fy - v[0])) / det;
                const float b2 = ((u[1] - u[0]) * (fy - v[0]) - (fx - u[0]) * (v[1] - v[0])) / det;
                const float b0 = 1.f - b1 - b2;
                if (b0 < -1e-5f || b1 < -1e-5f || b2 < -1e-5f || owner[(size_t)(y * S + x)] >= 0) continue;
                owner[(size_t)(y * S + x)] = (int)C.tx.size();
                Texel q{};
                q.at = y * S + x;
                q.p = canon(t[0]) * b0 + canon(t[1]) * b1 + canon(t[2]) * b2;
                const V3 n = nrm[t[0]] * b0 + nrm[t[1]] * b1 + nrm[t[2]] * b2;
                q.front = n.z / std::max(len(n), 1e-9f);
                q.edge = edge[t[0]] * b0 + edge[t[1]] * b1 + edge[t[2]] * b2;
                C.tx.push_back(q);
            }
    }
    const V3 eye = (C.outer_corner + C.inner_corner) * 0.5f;
    for (int i = 0; i < (int)C.tx.size(); ++i) {
        Texel& q = C.tx[(size_t)i];
        C.all.push_back(i);
        const V3 m = {std::fabs(q.p.x), q.p.y, q.p.z};
        q.d_up = q.d_lo = 99.f;
        if (len(m - eye) < 42.f) {
            const Closest a = closest(m, upper), b = closest(m, lower);
            q.d_up = a.d; q.t_up = a.t; q.above = a.side;
            q.d_lo = b.d; q.t_lo = b.t; q.below = -b.side;
            // Past the outer corner both lines carry on toward the temple, rising.
            q.past = m.x - C.outer_corner.x;
            const float out = step(-3.f, 1.f, q.past), dy = m.y - C.outer_corner.y;
            q.above += (dy - 0.35f * q.past - q.above) * out;
            q.below += (0.35f * q.past - dy - q.below) * out;
            C.eyes.push_back(i);
        }
        if (q.p.y > -30.f && q.p.y < 45.f) C.cheeks.push_back(i);
        if (q.p.y < 20.f) C.lower_face.push_back(i);
    }
    // Bilinear taps at the rims of the eye, mouth and outline read real values.
    std::vector<int> cur = owner;
    for (int it = 0; it < 6; ++it) {
        std::vector<int> next = cur;
        for (int y = 1; y + 1 < S; ++y)
            for (int x = 1; x + 1 < S; ++x) {
                const int at = y * S + x;
                if (cur[(size_t)at] >= 0) continue;
                for (int d : {-1, 1, -S, S, -S - 1, -S + 1, S - 1, S + 1})
                    if (cur[(size_t)(at + d)] >= 0) {
                        next[(size_t)at] = cur[(size_t)(at + d)];
                        C.pad.push_back({at, C.tx[(size_t)cur[(size_t)(at + d)]].at});
                        break;
                    }
            }
        cur.swap(next);
    }
    return C;
}

const Canvas& canvas(Regions::Atlas a) {
    static const Canvas soft = build_canvas(Regions::size(Regions::kSkin)), lids = build_canvas(Regions::size(Regions::kLids));
    return a == Regions::kLids ? lids : soft;
}

// Front-surface depth of the canonical head at (x, y).
float surface_z(float x, float y) {
    float best = 1e9f, z = 0.f;
    for (int i = 0; i < ARKIT_NPTS; ++i) {
        const V3 v = canon(i);
        const float d = (v.x - x) * (v.x - x) + (v.y - y) * (v.y - y) - 0.02f * v.z;
        if (d < best) { best = d; z = v.z; }
    }
    return z;
}
V3 on_face(float x, float y) { return {x, y, surface_z(x, y)}; }

// r²/σ² to a soft ellipse on the cheek of p's side: axes a (outward) and b (up)
// in the skin's own surface, turned by `angle` toward the temple.
struct Patch { V3 c; float ia, ib, cs, sn; };
Patch patch(V3 c, float a, float b, float angle_deg) {
    const float r = angle_deg * 3.14159265f / 180.f;
    return {c, 1.f / a, 1.f / b, std::cos(r), std::sin(r)};
}
inline float patch_r2(const Patch& e, V3 p) {
    const float dx = std::fabs(p.x) - e.c.x, dz = p.z - e.c.z, dy = p.y - e.c.y;
    const float u = std::copysign(std::sqrt(dx * dx + 0.7f * dz * dz), dx);
    const float s = (u * e.cs + dy * e.sn) * e.ia, t = (dy * e.cs - u * e.sn) * e.ib;
    return s * s + t * t;
}

// Distance² to segment ab on p's side, and where along it.
struct Seg { V3 a, e; float inv; };
Seg seg(V3 a, V3 b) { const V3 e = b - a; return {a, e, 1.f / std::max(dot(e, e), 1e-6f)}; }
inline float seg_d2(const Seg& s, V3 p, float& t) {
    const V3 m = V3{std::fabs(p.x), p.y, p.z} - s.a;
    t = std::clamp(dot(m, s.e) * s.inv, 0.f, 1.f);
    const V3 r = m - s.e * t;
    return dot(r, r);
}

uint32_t hash_u32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
    return x;
}
struct Rng {
    uint32_t s;
    float next() { s = hash_u32(s + 0x9e3779b9u); return (float)(s & 0xffffff) / 16777216.f; }
};

enum Layer { kBase, kConceal, kContour, kBlush, kLidL, kCreaseL, kOuterL, kLowerL, kInnerL,
             kHighlight, kBronzer, kDew, kFreckleL, kLayers };

}  // namespace

const HeadTopology& head_topology() {
    static const HeadTopology t = build_topology();
    return t;
}

BlushPatch blush_patch(const Look& L) {
    static const BlushPatch kShapes[] = {
        {42.f, -2.f, 14.f, 11.f, 28.f, 0.f},     // apples: outer half of the cheek, lifted
        {52.f,  7.f, 17.f,  9.f, 46.f, 0.f},     // draped: cheekbone to temple
        {39.f,  1.f, 15.f,  9.f, 14.f, 0.8f},    // sun-kissed: where the sun lands
        {36.f,  9.f, 13.f,  6.f, 14.f, 0.15f}};  // under-eye
    const auto& b = L.blush;
    const BlushPatch& k = kShapes[(int)b.shape];
    return {k.x + b.out_mm, k.y + b.up_mm, k.a * b.size, k.b * b.size, k.angle + b.angle, std::max(b.nose, k.nose)};
}

ContourLine contour_line(const Look& L) {
    const float up = L.contour.up_mm, tilt = std::tan(L.contour.angle * 3.14159265f / 180.f) * 28.f;
    return {63.f, -4.f + up + tilt, 41.f, -21.f + up - tilt * 0.3f};
}

Regions::Regions() : keys_(kLayers) {
    for (Atlas a : {kSkin, kLids, kGlow, kFreckles})
        px_[a].assign((size_t)size(a) * (size_t)size(a) * (a == kFreckles ? 1 : 4), 0);
}

template <class F>
void Regions::paint(Atlas atlas, int channel, const std::vector<int>& where, F coverage) {
    const Canvas& C = canvas(atlas);
    uint8_t* px = px_[atlas].data() + channel;
    for (int i : where) {
        const Texel& q = C.tx[(size_t)i];
        px[(size_t)q.at * 4] = (uint8_t)(std::clamp(coverage(q), 0.f, 1.f) * 255.f + 0.5f);
    }
    for (const auto& [to, from] : C.pad) px[(size_t)to * 4] = px[(size_t)from * 4];
}

bool Regions::changed(int layer, std::initializer_list<float> key) {
    auto& k = keys_[(size_t)layer];
    if (!k.empty() && std::equal(k.begin(), k.end(), key.begin(), key.end())) return false;
    k.assign(key);
    return true;
}

unsigned Regions::bake(const Look& L) {
    static_assert(size(kGlow) == size(kSkin), "they share a canvas");
    const Canvas &C = canvas(kSkin), &lids = canvas(kLids);
    unsigned dirty = first_ ? (1u << kAtlases) - 1u : 0u;

    if (first_) {
        // Skin finish: everywhere but the eyes, gone before the mesh ends.
        paint(kSkin, 0, C.all, [](const Texel& q) {
            return step(0.5f, 16.f, q.edge) * step(0.8f, 3.f, std::min(q.d_up, q.d_lo));
        });
        // The trough from the inner corner across the cheekbone.
        paint(kSkin, 1, C.eyes, [](const Texel& q) {
            const float reach = 18.f - 6.f * step(0.4f, 0.f, q.t_lo);
            return step(0.6f, 2.6f, q.d_lo) * (1.f - step(0.45f * reach, reach, q.d_lo))
                 * step(0.f, 1.5f, q.below) * (1.f - step(0.f, 9.f, q.past));
        });
        // Where bare skin shines: forehead, cheekbones, nose, chin, bow.
        const Patch cheek = patch(on_face(42.f, 9.f), 15.f, 9.f, 25.f);
        paint(kGlow, 3, C.all, [&](const Texel& q) {
            const float x2 = q.p.x * q.p.x;
            float v = bump(patch_r2(cheek, q.p));
            v = unite(v, 0.7f * bump(x2 / (24.f * 24.f) + (q.p.y - 62.f) * (q.p.y - 62.f) / (13.f * 13.f)));
            v = unite(v, 0.9f * bump(x2 / (4.5f * 4.5f) + (q.p.y - 8.f) * (q.p.y - 8.f) / (13.f * 13.f)));
            v = unite(v, 0.5f * bump(x2 / 64.f + (q.p.y + 66.f) * (q.p.y + 66.f) / 49.f));
            return v * step(3.f, 14.f, q.edge) * step(2.f, 6.f, std::min(q.d_up, q.d_lo));
        });
        first_ = false;
    }

    if (changed(kContour, {L.contour.cheek, L.contour.jaw, L.contour.nose, L.contour.forehead,
                           L.contour.softness_mm, L.contour.up_mm, L.contour.angle})) {
        const auto& c = L.contour;
        const ContourLine l = contour_line(L);
        const Seg hollow = seg(on_face(l.x0, l.y0), on_face(l.x1, l.y1));
        const float s = c.softness_mm, is2 = 1.f / (s * s), n = 0.9f + 0.22f * s, in2 = 1.f / (n * n);
        paint(kSkin, 2, C.all, [&](const Texel& q) {
            float t;
            const float d2 = seg_d2(hollow, q.p, t);
            float v = c.cheek * bump(d2 * is2) * (1.f - 0.55f * t);
            const float rim = step(0.f, 5.f, q.edge) * (1.f - step(5.f, 8.f + 2.f * s, q.edge));
            v = unite(v, c.jaw * rim * step(-24.f, -46.f, q.p.y) * step(8.f, 26.f, std::fabs(q.p.x)));
            // The mesh ends a finger below the hairline: shade the temples and only
            // hint at the top, or the edge of the mesh would show as a band.
            const float hair = step(1.f, 15.f, q.edge) * (1.f - step(15.f, 26.f + 2.f * s, q.edge));
            v = unite(v, c.forehead * hair * step(34.f, 56.f, q.p.y) * (0.3f + 0.7f * step(18.f, 44.f, std::fabs(q.p.x))));
            const float side = std::fabs(q.p.x) - (6.8f + 0.12f * std::max(4.f - q.p.y, 0.f));
            v = unite(v, c.nose * bump(side * side * in2) * step(-4.f, 5.f, q.p.y)
                             * (1.f - step(17.f, 30.f, q.p.y)));
            return v * step(0.f, 5.f, q.edge);
        });
        dirty |= 1u << kSkin;
    }

    if (changed(kBlush, {(float)L.blush.shape, L.blush.size, L.blush.up_mm, L.blush.out_mm,
                         L.blush.angle, L.blush.softness, L.blush.nose})) {
        const auto& b = L.blush;
        const BlushPatch k = blush_patch(L);
        const Patch e = patch(on_face(k.x, k.y), k.a, k.b, k.angle);
        const float nose = k.nose;
        // Softness trades a flatter center for a longer fade.
        const float hard = 1.f - b.softness, widen = 0.75f + 0.5f * b.softness;
        const float iw2 = 1.f / (widen * widen);
        paint(kSkin, 3, C.cheeks, [&](const Texel& q) {
            const float r2 = patch_r2(e, q.p) * iw2;
            float v = bump(r2 * (1.f + hard * (0.45f * r2 - 0.5f)));
            const float ny = q.p.y - 4.f - b.up_mm * 0.3f, nx = std::fabs(q.p.x);
            v = unite(v, nose * 0.8f * bump(ny * ny / 36.f) * (1.f - step(8.f, 34.f, nx)) * step(-0.1f, 0.3f, q.front));
            return v * step(1.5f, 7.f, q.d_lo) * step(0.f, 1.5f, q.below + q.d_lo * 0.6f) * step(1.f, 12.f, q.edge);
        });
        dirty |= 1u << kSkin;
    }

    // ── Eyes ──
    const auto& sh = L.shadow;
    const float blend = sh.blend_mm;
    // Every zone ends below the brow and before the mesh edge.
    auto lid_field = [](const Texel& q) { return (1.f - step(12.f, 18.f, q.d_up)) * step(1.f, 6.f, q.edge); };
    auto above = [](const Texel& q) { return step(-0.6f, 0.5f, q.above); };
    if (changed(kLidL, {sh.zone[kLid].size_mm, blend})) {
        const float h = sh.zone[kLid].size_mm;
        paint(kLids, 0, lids.eyes, [&](const Texel& q) {
            return (1.f - step(h - blend, h + 0.6f * blend, q.d_up)) * above(q) * lid_field(q)
                 * (1.f - step(0.86f, 1.f, q.t_up)) * step(-0.02f, 0.1f, q.t_up);
        });
        dirty |= 1u << kLids;
    }
    if (changed(kCreaseL, {sh.zone[kCrease].size_mm, blend})) {
        const float h = sh.zone[kCrease].size_mm, w = 1.1f + 0.85f * blend, iw2 = 1.f / (w * w);
        paint(kLids, 1, lids.eyes, [&](const Texel& q) {
            const float d = q.d_up - h * (0.86f + 0.14f * step(0.f, 0.3f, q.t_up));
            const float up = d > 0.f ? 0.7f : 1.f;         // fades longer toward the brow
            return bump(d * d * up * iw2) * above(q) * lid_field(q)
                 * (1.f - step(0.62f, 0.98f, q.t_up)) * (0.75f + 0.25f * step(0.6f, 0.15f, q.t_up));
        });
        dirty |= 1u << kLids;
    }
    if (changed(kOuterL, {sh.zone[kOuter].size_mm, sh.zone[kCrease].size_mm, blend})) {
        const float r = sh.zone[kOuter].size_mm, h = sh.zone[kCrease].size_mm;
        const V3 o = C.outer_corner;
        const Seg wing = seg({o.x - 6.f, o.y + 2.5f, o.z + 2.f}, on_face(o.x + 0.8f * r, o.y + 2.f + 0.55f * r));
        const float w = 1.6f + blend, iw2 = 1.f / (w * w);
        paint(kLids, 2, lids.eyes, [&](const Texel& q) {
            float t;
            const float d2 = seg_d2(wing, q.p, t);
            const float thin = 1.f / (1.f - 0.6f * t);     // a brushed-out point, not a block
            float v = bump(d2 * iw2 * thin * thin) * (1.f - t * (0.35f + 0.65f * t));
            v = unite(v, 0.8f * step(0.4f, 0.08f, q.t_up) * (1.f - step(h - blend, h + blend, q.d_up)));
            return v * step(-1.2f, 1.6f, q.above) * lid_field(q);
        });
        dirty |= 1u << kLids;
    }
    if (changed(kLowerL, {sh.zone[kLower].size_mm, blend, sh.puff})) {
        const float h = sh.zone[kLower].size_mm, f = 0.5f * blend;
        paint(kLids, 3, lids.eyes, [&](const Texel& q) {
            const float fold = q.d_lo - (h + f + 1.4f);     // where a full lower lid turns under
            const float v = unite(1.f - step(0.25f * h, h + f, q.d_lo),
                                  0.8f * sh.puff * bump(fold * fold * (fold < 0.f ? 1.4f : 0.5f)) * step(0.f, 0.15f, q.t_lo));
            return v * step(-0.4f, 0.5f, q.below)
                 * (1.f - step(0.45f, 0.95f, q.t_lo)) * (1.f - step(0.f, 4.f, q.past)) * step(1.f, 6.f, q.edge);
        });
        dirty |= 1u << kLids;
    }
    if (changed(kInnerL, {sh.zone[kInner].size_mm})) {
        const float r = 0.55f * sh.zone[kInner].size_mm, ir2 = 1.f / (r * r);
        const V3 c = C.inner_corner + V3{-1.2f, -0.3f, 0.f};
        paint(kGlow, 0, C.eyes, [&](const Texel& q) {
            const V3 d = V3{std::fabs(q.p.x), q.p.y, q.p.z} - c;
            return bump(dot(d, d) * ir2);
        });
        dirty |= 1u << kGlow;
    }

    // ── Light and sun ──
    if (changed(kHighlight, {L.highlight.cheekbones, L.highlight.nose, L.highlight.brow_bone,
                             L.highlight.cupids_bow, L.highlight.size})) {
        const auto& h = L.highlight;
        const float k = h.size;
        const Seg bone = seg(on_face(43.f, 9.f), on_face(56.f, 21.f));
        const Seg bridge = seg(on_face(0.f, 24.f), on_face(0.f, 6.f));
        const Seg brow = seg(on_face(36.f, 38.f), on_face(49.f, 34.5f));
        const float ib = 1.f / (25.f * k * k), in = 1.f / (4.4f * k * k), iw = 1.f / (6.f * k * k);
        const float tip_y = C.nose_tip_y + 2.5f, bow_y = canon(head_topology().upper_lip[1][9]).y + 2.2f;
        paint(kGlow, 1, C.all, [&](const Texel& q) {
            float t;
            float v = h.cheekbones * bump(seg_d2(bone, q.p, t) * ib);
            v = unite(v, h.nose * 0.75f * bump(seg_d2(bridge, q.p, t) * in));
            const float ty = q.p.y - tip_y, x2 = q.p.x * q.p.x;
            v = unite(v, h.nose * bump((x2 / 20.f + ty * ty / 26.f) / (k * k)) * step(0.1f, 0.5f, q.front));
            v = unite(v, h.brow_bone * 0.8f * bump(seg_d2(brow, q.p, t) * iw));
            const float cy = q.p.y - bow_y;
            v = unite(v, h.cupids_bow * 0.8f * bump((x2 / 12.f + cy * cy / 2.4f) / (k * k)));
            return v * step(2.f, 8.f, q.edge) * step(1.5f, 4.f, std::min(q.d_up, q.d_lo));
        });
        dirty |= 1u << kGlow;
    }
    if (changed(kBronzer, {L.contour.up_mm})) {
        const Patch cheek = patch(on_face(50.f, 1.f + L.contour.up_mm), 17.f, 9.f, 30.f);
        paint(kGlow, 2, C.all, [&](const Texel& q) {
            float v = bump(patch_r2(cheek, q.p));
            v = unite(v, 0.6f * step(1.f, 16.f, q.edge) * (1.f - step(16.f, 44.f, q.edge)) * step(38.f, 60.f, q.p.y));
            const float y = q.p.y - 9.f;
            v = unite(v, 0.45f * bump(q.p.x * q.p.x / 49.f + y * y / 64.f));
            v = unite(v, 0.5f * (1.f - step(4.f, 22.f, q.edge)) * step(-30.f, -52.f, q.p.y));
            return v * step(0.f, 9.f, q.edge) * step(2.f, 6.f, std::min(q.d_up, q.d_lo));
        });
        dirty |= 1u << kGlow;
    }

    if (changed(kFreckleL, {L.freckles.density, L.freckles.size_mm, L.freckles.spread, (float)L.freckles.pattern})) {
        bake_freckles(L);
        dirty |= 1u << kFreckles;
    }
    return dirty;
}

// Freckles are scattered over the mesh by surface area and stamped through the
// triangles' own UV frames, so they keep their size in millimetres.
void Regions::bake_freckles(const Look& L) {
    constexpr int S = size(kFreckles);
    auto& px = px_[kFreckles];
    std::fill(px.begin(), px.end(), (uint8_t)0);
    const auto& f = L.freckles;
    auto zone = [&](V3 p, float front) {
        const float x = std::fabs(p.x), wide = 0.75f + 0.9f * f.spread;
        const float nose = bump(x * x / (100.f * wide) + (p.y - 6.f) * (p.y - 6.f) / (49.f * wide));
        const float cx = x - 30.f, cy = p.y - 1.f;
        const float cheek = bump(cx * cx / (110.f * wide * wide) + cy * cy / (42.f * wide * wide));
        const float rest = step(0.55f, 1.f, f.spread) * 0.35f * step(-75.f, -50.f, p.y) * (1.f - step(66.f, 84.f, p.y));
        return std::max(std::max(nose, cheek), rest) * step(0.05f, 0.35f, front);
    };
    std::vector<float> cum(ARKIT_NTRI);
    float total = 0.f;
    for (int t = 0; t < ARKIT_NTRI; ++t) {
        const auto& tr = k_arkit_tris[t];
        const V3 n = cross(canon(tr[1]) - canon(tr[0]), canon(tr[2]) - canon(tr[0]));
        const V3 c = (canon(tr[0]) + canon(tr[1]) + canon(tr[2])) * (1.f / 3.f);
        total += 0.5f * len(n) * zone(c, n.z / std::max(len(n), 1e-9f));
        cum[(size_t)t] = total;
    }
    if (total <= 0.f) return;
    Rng rng{(uint32_t)f.pattern * 7919u + 17u};
    const int want = (int)(f.density * 260.f * (0.6f + 0.8f * f.spread));
    std::vector<V3> placed;
    for (int tries = 0; tries < want * 4 && (int)placed.size() < want; ++tries) {
        const int t = (int)(std::lower_bound(cum.begin(), cum.end(), rng.next() * total) - cum.begin());
        const auto& tr = k_arkit_tris[std::min(t, ARKIT_NTRI - 1)];
        float a = rng.next(), b = rng.next();
        if (a + b > 1.f) { a = 1.f - a; b = 1.f - b; }
        const V3 e1 = canon(tr[1]) - canon(tr[0]), e2 = canon(tr[2]) - canon(tr[0]);
        const V3 p = canon(tr[0]) + e1 * a + e2 * b;
        // A few strong ones among many faint, small ones.
        const float big = rng.next(), rad = f.size_mm * (0.22f + 0.42f * big * big);
        const float dark = 0.25f + 0.75f * rng.next() * rng.next() + 0.25f * big * big;
        const float turn = rng.next() * 3.14159f, squash = 1.f + 0.7f * rng.next(), wob = rng.next() * 6.28f;
        if (std::any_of(placed.begin(), placed.end(), [&](V3 q) { return len(q - p) < 1.3f * f.size_mm; })) continue;
        placed.push_back(p);
        // mm per texel along u and v, from this triangle's UV frame.
        const float* u0 = k_arkit_uv[tr[0]];
        const float du1 = (k_arkit_uv[tr[1]][0] - u0[0]) * S, dv1 = (k_arkit_uv[tr[1]][1] - u0[1]) * S;
        const float du2 = (k_arkit_uv[tr[2]][0] - u0[0]) * S, dv2 = (k_arkit_uv[tr[2]][1] - u0[1]) * S;
        const float det = du1 * dv2 - du2 * dv1;
        if (std::fabs(det) < 1e-6f) continue;
        const V3 pu = (e1 * dv2 - e2 * dv1) * (1.f / det), pv = (e2 * du1 - e1 * du2) * (1.f / det);
        const V3 n = cross(e1, e2) * (1.f / std::max(len(cross(e1, e2)), 1e-9f));
        V3 ax = e1 * (1.f / std::max(len(e1), 1e-9f));
        const V3 ay0 = cross(n, ax);
        ax = ax * std::cos(turn) + ay0 * std::sin(turn);
        const V3 ay = cross(n, ax);
        const float cu = u0[0] * S + du1 * a + du2 * b - 0.5f, cv = u0[1] * S + dv1 * a + dv2 * b - 0.5f;
        const float reach = 2.2f * rad;
        const int ru = std::min((int)std::ceil(reach / std::max(len(pu), 1e-3f)) + 1, 24);
        const int rv = std::min((int)std::ceil(reach / std::max(len(pv), 1e-3f)) + 1, 24);
        for (int y = std::max((int)cv - rv, 0); y <= std::min((int)cv + rv + 1, S - 1); ++y)
            for (int x = std::max((int)cu - ru, 0); x <= std::min((int)cu + ru + 1, S - 1); ++x) {
                const V3 d = pu * ((float)x - cu) + pv * ((float)y - cv);
                const float dx = dot(d, ax), dy = dot(d, ay) * squash;
                const float r = std::sqrt(dx * dx + dy * dy) / rad;
                const float rim = 1.f + 0.18f * std::sin(3.f * std::atan2(dy, dx) + wob);
                const float v = dark * (1.f - step(0.35f * rim, 1.5f * rim, r));
                uint8_t& out = px[(size_t)y * S + (size_t)x];
                out = std::max(out, (uint8_t)(std::min(v, 1.f) * 255.f + 0.5f));
            }
    }
}

}  // namespace makeup

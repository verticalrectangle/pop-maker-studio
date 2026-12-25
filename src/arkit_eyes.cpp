// arkit_eyes.cpp — the real eyelids on every ARKit frame (see arkit_eyes.h).
#include "arkit_eyes.h"
#include "paths.h"   // app_models_dir()
#include <onnxruntime_cxx_api.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <cstring>
#include <limits>
#include <memory>
#include <queue>
#include <string>
#include <utility>
#include <vector>

namespace {

// ── Small math ───────────────────────────────────────────────────────────────
struct V3 { float x = 0.f, y = 0.f, z = 0.f; };
inline V3 v3(float x, float y, float z) { V3 r; r.x = x; r.y = y; r.z = z; return r; }
inline V3 operator+(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
inline V3 operator-(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
inline V3 operator*(V3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) {
    return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
inline float length(V3 a) { return std::sqrt(dot(a, a)); }
inline V3 normalize(V3 a) { const float l = length(a); return l > 1e-12f ? a * (1.f / l) : a; }
inline float smooth01(float t) { t = std::clamp(t, 0.f, 1.f); return t * t * (3.f - 2.f * t); }
inline bool finite3(V3 a) { return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z); }
inline V3 vert(const ARKitFace3D& f, int i) { return v3(f.verts[i][0], f.verts[i][1], f.verts[i][2]); }

// Column-major 4x4 (simd_float4x4 memory layout).
void mat4_mul(const float* a, const float* b, float* out) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            float acc = 0.f;
            for (int k = 0; k < 4; ++k) acc += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = acc;
        }
}

// ── Topology ─────────────────────────────────────────────────────────────────
constexpr int kCrop = 256;   // landmark model input
constexpr int kRim = 24;     // rim vertices per eye: 12 upper + 12 lower interior
constexpr int kMpPts = 9;    // MediaPipe lid contour points
// MediaPipe 478-mesh lid contours, outer → inner corner: [mesh eye][upper, lower].
const int kMpLid[2][2][kMpPts] = {
    {{33, 246, 161, 160, 159, 158, 157, 173, 133}, {33, 7, 163, 144, 145, 153, 154, 155, 133}},
    {{263, 466, 388, 387, 386, 385, 384, 398, 362}, {263, 249, 390, 373, 374, 380, 381, 382, 362}}};

// Lip contours, [outer, inner][upper, lower], and brow edges, [person's right,
// left][upper, lower]. Every row runs from the person's right to their left.
constexpr int kMpLipPts = 11;
const int kMpLips[2][2][kMpLipPts] = {
    {{61, 185, 40, 39, 37, 0, 267, 269, 270, 409, 291}, {61, 146, 91, 181, 84, 17, 314, 405, 321, 375, 291}},
    {{78, 191, 80, 81, 82, 13, 312, 311, 310, 415, 308}, {78, 95, 88, 178, 87, 14, 317, 402, 318, 324, 308}}};
const int kMpBrows[2][2][kBrowPts] = {
    {{70, 63, 105, 66, 107}, {46, 53, 52, 65, 55}},
    {{336, 296, 334, 293, 300}, {285, 295, 282, 283, 276}}};

// Rim slot k of eye e: 0..11 the upper rim (corners at 0 and 11), 12..23 the
// lower rim's interior vertices.
int rim_vertex(int e, int k) { return k < 12 ? kArkitUpper[e][k] : kArkitLower[e][k - 11]; }

// ── The frame's camera, in anchor space ──────────────────────────────────────
struct Cam {
    float mv[16], mvp[16], proj[16];
    float W = 0.f, H = 0.f;
    V3 origin;   // camera center

    void setup(const ARKitFace3D& f) {
        mat4_mul(f.view, f.model, mv);
        mat4_mul(f.proj, mv, mvp);
        std::memcpy(proj, f.proj, sizeof(proj));
        W = (float)f.w;
        H = (float)f.h;
        const V3 t = v3(mv[12], mv[13], mv[14]);   // origin = -Rᵀt (rigid view·model)
        origin = v3(-(mv[0] * t.x + mv[1] * t.y + mv[2] * t.z),
                    -(mv[4] * t.x + mv[5] * t.y + mv[6] * t.z),
                    -(mv[8] * t.x + mv[9] * t.y + mv[10] * t.z));
    }
    bool to_px(V3 p, float& x, float& y) const {
        const float cx = mvp[0] * p.x + mvp[4] * p.y + mvp[8] * p.z + mvp[12];
        const float cy = mvp[1] * p.x + mvp[5] * p.y + mvp[9] * p.z + mvp[13];
        const float cw = mvp[3] * p.x + mvp[7] * p.y + mvp[11] * p.z + mvp[15];
        if (cw <= 1e-6f) return false;
        x = (cx / cw * 0.5f + 0.5f) * W;
        y = (0.5f - cy / cw * 0.5f) * H;
        return true;
    }
    // Unit direction of the camera ray through pixel (x, y). ARKit's
    // projection is perspective (clip.w = -z_view): a view-space point
    // (X, Y, -1) lands on ndc = (p0·X + p4·Y - p8, p1·X + p5·Y - p9).
    V3 ray(float x, float y) const {
        const float nx = 2.f * x / W - 1.f + proj[8];
        const float ny = 1.f - 2.f * y / H + proj[9];
        const float det = proj[0] * proj[5] - proj[4] * proj[1];
        const float X = (nx * proj[5] - proj[4] * ny) / det;
        const float Y = (proj[0] * ny - nx * proj[1]) / det;
        const V3 d = v3(X, Y, -1.f);   // view space → anchor space: Rᵀ·d
        return normalize(v3(mv[0] * d.x + mv[1] * d.y + mv[2] * d.z,
                            mv[4] * d.x + mv[5] * d.y + mv[6] * d.z,
                            mv[8] * d.x + mv[9] * d.y + mv[10] * d.z));
    }
    V3 view_dir(V3 a) const {   // anchor → view space direction
        return v3(mv[0] * a.x + mv[4] * a.y + mv[8] * a.z,
                  mv[1] * a.x + mv[5] * a.y + mv[9] * a.z,
                  mv[2] * a.x + mv[6] * a.y + mv[10] * a.z);
    }
    V3 view_point(V3 a) const { return view_dir(a) + v3(mv[12], mv[13], mv[14]); }
    V3 forward() const { return v3(-mv[2], -mv[6], -mv[10]); }   // view -z in anchor space (Rᵀ·(0,0,-1))
};

// Where the camera ray through pixel (x, y) is at v's depth: the rim vertex
// moved within the image plane, so it lands exactly on (x, y) and keeps
// ARKit's depth. (Sliding within the lid's local surface instead turned a
// 1 mm image move near the eye corners — skin steep to the camera — into
// 2–3 mm of depth.)
V3 lift(const Cam& cam, float x, float y, V3 v) {
    const V3 d = cam.ray(x, y);
    const V3 fwd = cam.forward();
    return cam.origin + d * (dot(v - cam.origin, fwd) / std::max(dot(d, fwd), 1e-3f));
}

// ── Landmark model ───────────────────────────────────────────────────────────
struct Model {
    bool tried = false;
    std::unique_ptr<Ort::Env> env;
    std::unique_ptr<Ort::Session> sess;
    std::vector<float> input;

    bool ensure() {
        if (tried) return sess != nullptr;
        tried = true;
        const std::string path = app_models_dir() + "/face/face_landmarks_v2.onnx";
        try {
            env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_ERROR, "pms-eyelid");
            Ort::SessionOptions o;
            o.SetIntraOpNumThreads(2);   // the live app keeps its cores
            o.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
            sess = std::make_unique<Ort::Session>(*env, path.c_str(), o);
        } catch (const std::exception& e) {
            fprintf(stderr, "[arkit_eyes] landmark model unavailable (%s): %s\n", path.c_str(), e.what());
            sess.reset();
        }
        input.assign((size_t)kCrop * kCrop * 3, 0.f);
        return sess != nullptr;
    }
    // 478 × (x, y, z) in crop pixels; false without a confident face.
    bool run(float* mesh) {
        int64_t shape[4] = {1, kCrop, kCrop, 3};
        Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value in = Ort::Value::CreateTensor<float>(mem, input.data(), input.size(), shape, 4);
        const char* in_names[] = {"input_12"};
        const char* out_names[] = {"Identity", "Identity_1"};   // mesh, face flag (logit)
        try {
            auto out = sess->Run(Ort::RunOptions{nullptr}, in_names, &in, 1, out_names, 2);
            const float flag = out[1].GetTensorData<float>()[0];
            if (1.f / (1.f + std::exp(-flag)) < 0.5f) return false;
            std::memcpy(mesh, out[0].GetTensorData<float>(), sizeof(float) * 478 * 3);
            return true;
        } catch (const std::exception& e) {
            fprintf(stderr, "[arkit_eyes] inference: %s\n", e.what());
            return false;
        }
    }
};

// Roll-normalized crop centered (cx, cy), `size` frame px wide, sampled
// bilinearly at crop pixel centers into the model input (RGB in [0, 1]).
// Crop point q (crop px) ↔ frame c + R(roll)·(q/256·size − size/2).
void sample_crop(const ArkitPixels& px, float cx, float cy, float size, float roll, float* out) {
    const float cr = std::cos(roll), sr = std::sin(roll), k = size / (float)kCrop;
    const bool bgr = px.bpp == 4 && !px.rgba;
    const int ri = bgr ? 2 : 0, bi = bgr ? 0 : 2;
    for (int y = 0; y < kCrop; ++y) {
        const float ly = ((float)y + 0.5f) * k - 0.5f * size;
        for (int x = 0; x < kCrop; ++x) {
            const float lx = ((float)x + 0.5f) * k - 0.5f * size;
            const float fx = cx + lx * cr - ly * sr - 0.5f;   // pixel-index space
            const float fy = cy + lx * sr + ly * cr - 0.5f;
            const int x0 = (int)std::floor(fx), y0 = (int)std::floor(fy);
            const float ax = fx - (float)x0, ay = fy - (float)y0;
            float acc[3] = {0.f, 0.f, 0.f};
            for (int t = 0; t < 4; ++t) {
                const int sx = x0 + (t & 1), sy = y0 + (t >> 1);
                if (sx < 0 || sy < 0 || sx >= px.w || sy >= px.h) continue;   // zero outside
                const float w = ((t & 1) ? ax : 1.f - ax) * ((t >> 1) ? ay : 1.f - ay);
                const uint8_t* p = px.data + (size_t)sy * (size_t)px.stride + (size_t)sx * (size_t)px.bpp;
                acc[0] += w * p[ri];
                acc[1] += w * p[1];
                acc[2] += w * p[bi];
            }
            float* o = out + ((size_t)y * kCrop + (size_t)x) * 3;
            o[0] = acc[0] * (1.f / 255.f);
            o[1] = acc[1] * (1.f / 255.f);
            o[2] = acc[2] * (1.f / 255.f);
        }
    }
}

// ── Temporal filter ──────────────────────────────────────────────────────────
// One-euro filter on a 3D point (meters): the landmark net's contours jitter
// about ±0.3 mm on a still face; lid motion (blinks travel ~0.1 m/s) opens the
// cutoff so blinks pass with about a frame of lag.
constexpr float kMinCut = 1.5f, kBeta = 400.f, kDCut = 10.f;
struct Euro3 {
    bool init = false;
    V3 x, dx;
    V3 step(V3 v, float dt) {
        if (!init || !finite3(x)) { x = v; dx = V3{}; init = true; return v; }
        const float fs = 1.f / std::max(dt, 1e-3f);
        auto alpha = [fs](float fc) { return 1.f / (1.f + fs / (6.2831853f * fc)); };
        dx = dx + ((v - x) * fs - dx) * alpha(kDCut);
        x = x + (v - x) * alpha(kMinCut + kBeta * length(dx));
        if (!finite3(x)) { x = v; dx = V3{}; }
        return x;
    }
};

// ── Lid skin falloff ─────────────────────────────────────────────────────────
// Each lid-skin vertex near an eye moves by a blend of the rim displacements,
// weighted by geodesic distance along the mesh (edges never cross the eye
// hole, so upper-lid skin follows the upper rim and lower-lid skin the lower)
// and faded to zero 7 mm up the upper lid / 5 mm down the lower lid. Built
// once from the first face: topology is fixed and the distances barely move.
constexpr float kSkinRadius = 0.009f, kSigma = 0.002f, kFallUpper = 0.007f, kFallLower = 0.005f;
struct SkinW { int v; float fall; int n; int j[8]; float w[8]; };
struct Patch { std::vector<SkinW> skin; };

void build_patches(const ARKitFace3D& f, Patch patch[2]) {
    std::vector<std::vector<std::pair<int, float>>> nbr(ARKIT_NPTS);
    for (int t = 0; t < ARKIT_NTRI; ++t)
        for (int a = 0; a < 3; ++a) {
            const int u = k_arkit_tris[t][a], v = k_arkit_tris[t][(a + 1) % 3];
            const float d = length(vert(f, u) - vert(f, v));
            nbr[(size_t)u].push_back({v, d});
            nbr[(size_t)v].push_back({u, d});
        }
    std::vector<float> dist(ARKIT_NPTS);
    std::vector<char> done(ARKIT_NPTS);
    for (int e = 0; e < 2; ++e) {
        std::vector<std::vector<std::pair<float, int>>> near(ARKIT_NPTS);   // (distance, rim slot)
        std::vector<char> is_rim(ARKIT_NPTS, 0);
        for (int k = 0; k < kRim; ++k) is_rim[(size_t)rim_vertex(e, k)] = 1;
        for (int k = 0; k < kRim; ++k) {   // Dijkstra from each rim vertex, 9 mm out
            std::fill(dist.begin(), dist.end(), std::numeric_limits<float>::infinity());
            std::fill(done.begin(), done.end(), 0);
            using QE = std::pair<float, int>;
            std::priority_queue<QE, std::vector<QE>, std::greater<QE>> q;
            const int src = rim_vertex(e, k);
            dist[(size_t)src] = 0.f;
            q.push({0.f, src});
            while (!q.empty()) {
                const auto [d, u] = q.top();
                q.pop();
                if (done[(size_t)u]) continue;   // equal-length paths push a vertex twice
                done[(size_t)u] = 1;
                if (!is_rim[(size_t)u]) near[(size_t)u].push_back({d, k});
                for (const auto& [v, w] : nbr[(size_t)u]) {
                    const float nd = d + w;
                    if (nd < dist[(size_t)v] && nd < kSkinRadius) {
                        dist[(size_t)v] = nd;
                        q.push({nd, v});
                    }
                }
            }
        }
        for (int v = 0; v < ARKIT_NPTS; ++v) {
            auto& cand = near[(size_t)v];
            if (cand.empty()) continue;
            std::sort(cand.begin(), cand.end());
            const bool lower = cand[0].second >= 12;   // nearest rim vertex is on the lower lid
            const float fall = 1.f - smooth01(cand[0].first / (lower ? kFallLower : kFallUpper));
            if (fall < 1e-3f) continue;
            SkinW s{};
            s.v = v;
            s.fall = fall;
            s.n = std::min((int)cand.size(), 8);
            for (int i = 0; i < s.n; ++i) {
                s.j[i] = cand[(size_t)i].second;
                s.w[i] = std::exp(-cand[(size_t)i].first * cand[(size_t)i].first / (2.f * kSigma * kSigma));
            }
            patch[e].skin.push_back(s);
        }
    }
}

// How squarely eye e faces the camera, from head pose alone (never the lid,
// whose normals tilt down as it closes): each eye region faces ~15° outward
// from the face's forward axis. ~0.9 facing the camera; the far eye of a head
// turned 24° reads ~0.6, where the landmark net's foreshortened lid outline is
// no longer trustworthy.
float facing(const ARKitFace3D& f, const Cam& cam, int e) {
    constexpr float kLat = 0.2588190f, kFwd = 0.9659258f;   // sin, cos 15°
    float c3[3];
    arkit_eye_center(f, e, c3);
    const V3 n = cam.view_dir(v3(e == 0 ? -kLat : kLat, 0.f, kFwd));
    return dot(normalize(n), normalize(cam.view_point(v3(c3[0], c3[1], c3[2])) * -1.f));
}

// ── State ────────────────────────────────────────────────────────────────────
constexpr int kFeaturePts = 4 * kLipPts + 4 * kBrowPts;
struct State {
    Model model;
    bool patch_ready = false;
    Patch patch[2];
    double last_t = -1.0;
    Euro3 filt[2][kRim];
    float lean[2] = {-1.f, -1.f};   // see lid_lean; < 0: start over
    Euro3 feature[kFeaturePts];   // lips, then brows
};
State g;
std::atomic<double> g_used_t{-1e30};
std::atomic<int> g_mode{(int)ArkitEyesMode::Auto};

void reset_eye(int e) { for (auto& f : g.filt[e]) f.init = false; g.lean[e] = -1.f; }
void reset_features() { for (auto& f : g.feature) f.init = false; }

// ── Which upper lid is right ─────────────────────────────────────────────────
// The two trackers fail in opposite ways: ARKit's rim rides onto a lid lowered
// to look down, the landmark net's lid lags above one that is half closed. The
// pixels decide: lashes and lid shadow draw a dark line right under the lid's
// edge. Returns 0 for the net's line, 1 for ARKit's, or in between — one value
// for the whole lid, so it can never tear the line. (x, net[k]) and (x, ark[k])
// are the same rim points in the eye's frame, O + u·x + v·y in the image.
float lid_lean(const ArkitPixels& px, const float O[2], float ux, float uy, float vx, float vy,
               const float* x, const float* net, const float* ark, int n, float ppmm) {
    auto dark = [&](float ex, float ey) {
        float acc = 0.f;
        for (int t = -1; t <= 1; ++t) {
            const float a = ex + (float)t * 0.3f * ppmm;
            const int sx = std::clamp((int)std::lround(O[0] + ux * a + vx * ey), 0, px.w - 1);
            const int sy = std::clamp((int)std::lround(O[1] + uy * a + vy * ey), 0, px.h - 1);
            acc += (float)px.data[(size_t)sy * (size_t)px.stride + (size_t)sx * (size_t)px.bpp + 1];
        }
        return acc / 3.f;
    };
    float best = -1e9f, at = 0.f, apart = 0.f;
    for (int k = 0; k < n; ++k) apart += std::fabs(net[k] - ark[k]) / (float)n;
    if (apart < 0.25f * ppmm) return 0.f;
    for (int i = 0; i <= 8; ++i) {
        const float a = (float)i / 8.f;
        float score = 0.f;
        for (int k = 0; k < n; ++k) {
            const float y = net[k] + (ark[k] - net[k]) * a;
            float lid = 0.f, line = 0.f;
            for (int j = 0; j < 3; ++j) {
                lid += dark(x[k], y - (0.5f + 0.35f * (float)j) * ppmm) / 3.f;
                line += dark(x[k], y + (0.05f + 0.25f * (float)j) * ppmm) / 3.f;
            }
            score += (lid - line) / std::max(lid, 16.f) / (float)n;
        }
        score -= 0.03f * a;                     // the net unless the pixels say otherwise
        if (score > best) { best = score; at = a; }
    }
    return at;
}

// ── Lips and brows ───────────────────────────────────────────────────────────
struct Chroma { float r = 0.f, b = 0.f, y = 0.f; };   // redness and blueness, free of exposure; luma
Chroma operator+(Chroma a, Chroma b) { return {a.r + b.r, a.b + b.b, a.y + b.y}; }
Chroma operator*(Chroma a, float s) { return {a.r * s, a.b * s, a.y * s}; }

// Mean color of a small patch; `r` px between samples, as chroma is subsampled.
Chroma patch_color(const ArkitPixels& px, float x, float y, float r) {
    const int ri = px.bpp == 4 && !px.rgba ? 2 : 0, bi = 2 - ri;
    float sum[3] = {0.f, 0.f, 0.f};
    for (int j = -1; j <= 1; ++j)
        for (int i = -1; i <= 1; ++i) {
            const int sx = std::clamp((int)std::lround(x + (float)i * r), 0, px.w - 1);
            const int sy = std::clamp((int)std::lround(y + (float)j * r), 0, px.h - 1);
            const uint8_t* p = px.data + (size_t)sy * (size_t)px.stride + (size_t)sx * (size_t)px.bpp;
            sum[0] += p[ri]; sum[1] += p[1]; sum[2] += p[bi];
        }
    const float t = std::max(sum[0] + sum[1] + sum[2], 1.f);
    return {(sum[0] - sum[1]) / t, (sum[2] - 0.5f * (sum[0] + sum[1])) / t, t / 27.f};
}

float interp(const float* x, const float* y, int n, float at) {
    int i = 0;
    while (i < n - 2 && x[i + 1] < at) ++i;
    const float f = std::clamp((at - x[i]) / std::max(x[i + 1] - x[i], 1e-3f), 0.f, 1.f);
    return y[i] + (y[i + 1] - y[i]) * f;
}

// The smoothest cheap path through columns of candidate heights: cost[c][h] plus
// `stiff` × (change of height, relative to `shape`, in steps)².
constexpr int kCols = 41, kMaxSteps = 64;
void best_path(const float (*cost)[kMaxSteps], const int* limit, const float* shape, float stiff, float* out) {
    static float acc[kCols][kMaxSteps];
    static int from[kCols][kMaxSteps];
    for (int h = 0; h <= limit[0]; ++h) acc[0][h] = cost[0][h];
    for (int c = 1; c < kCols; ++c)
        for (int h = 0; h <= limit[c]; ++h) {
            float best = 1e30f;
            for (int g = std::max(h - 10, 0); g <= std::min(h + 10, limit[c - 1]); ++g) {
                const float d = (float)(h - g) - (shape[c] - shape[c - 1]);
                const float v = acc[c - 1][g] + stiff * d * d;
                if (v < best) { best = v; from[c][h] = g; }
            }
            acc[c][h] = cost[c][h] + best;
        }
    int h = 0;
    for (int g = 1; g <= limit[kCols - 1]; ++g) if (acc[kCols - 1][g] < acc[kCols - 1][h]) h = g;
    for (int c = kCols - 1; c >= 0; --c) {
        // Between steps, by the parabola through the neighbors.
        float sub = 0.f;
        if (h > 0 && h < limit[c]) {
            const float a = acc[c][h - 1], b = acc[c][h], d = acc[c][h + 1], k = a - 2.f * b + d;
            if (a < 1e29f && d < 1e29f && k > 1e-9f) sub = std::clamp(0.5f * (a - d) / k, -0.5f, 0.5f);
        }
        out[c] = (float)h + sub;
        if (c) h = from[c][h];
    }
}

// Fits both lips to the pixels. The mouth becomes columns across the line
// between its corners; in each, the seam is the darkest line near the
// landmarks' or ARKit's, and a lip ends where its color turns into the skin just beyond.
// The landmarks lead only where the pixels show nothing, and near the corners
// neither may go past lip_reach_mm. In and out: [outer, inner][upper, lower]
// px; `mesh` is
// ARKit's seam (17 points, px), `rim` the same points in anchor space.
void fit_lips(const ArkitPixels& px, const float (&lm)[2][2][kMpLipPts][2], float ppmm, const float (*mesh)[2], const float (*rim)[3],
              float (&out)[2][2][kLipPts][2]) {
    const float* A = lm[0][0][0];
    const float* B = lm[0][0][kMpLipPts - 1];
    const float W = std::max(std::hypot(B[0] - A[0], B[1] - A[1]), 1.f);
    const float ux = (B[0] - A[0]) / W, uy = (B[1] - A[1]) / W;
    float vx = -uy, vy = ux;                              // toward the chin
    if ((lm[0][1][5][0] - lm[0][0][5][0]) * vx + (lm[0][1][5][1] - lm[0][0][5][1]) * vy < 0.f) { vx = -vx; vy = -vy; }
    auto at = [&](float x, float y, float o[2]) { o[0] = A[0] + ux * x + vx * y; o[1] = A[1] + uy * x + vy * y; };

    // Landmark lines as heights over the corner line, by column.
    float X[kCols], line[2][2][kCols];
    for (int c = 0; c < kCols; ++c) X[c] = W * (float)c / (float)(kCols - 1);
    for (int ring = 0; ring < 2; ++ring)
        for (int l = 0; l < 2; ++l) {
            float xs[kMpLipPts + 2], ys[kMpLipPts + 2];
            int n = 0;
            if (ring) { xs[n] = 0.f; ys[n++] = 0.f; }       // the inner lines start inside the corners
            for (const auto& p : lm[ring][l]) {
                const float dx = p[0] - A[0], dy = p[1] - A[1];
                const float x = dx * ux + dy * uy;
                if (n && x <= xs[n - 1]) continue;
                xs[n] = x; ys[n++] = dx * vx + dy * vy;
            }
            if (ring) { xs[n] = std::max(W, xs[n - 1] + 1.f); ys[n++] = 0.f; }
            for (int c = 0; c < kCols; ++c) line[ring][l][c] = interp(xs, ys, n, X[c]);
        }

    constexpr float kStep = 0.25f;                        // mm
    static float cost[kCols][kMaxSteps];
    int limit[kCols];
    float shape[kCols], path[kCols], seam[kCols], gap[kCols];
    for (int c = 0; c < kCols; ++c) {
        seam[c] = 0.5f * (line[1][0][c] + line[1][1][c]);
        gap[c] = std::max(line[1][1][c] - line[1][0][c], 0.f);
    }

    Chroma lit;
    for (int c = kCols / 3; c < kCols * 2 / 3; ++c)
        for (int l = 0; l < 2; ++l) {
            float q[2];
            at(X[c], line[0][l][c] + (l ? 3.f : -3.f) * ppmm, q);
            lit = lit + patch_color(px, q[0], q[1], 0.4f * ppmm) * (1.f / (float)(2 * (kCols * 2 / 3 - kCols / 3)));
        }
    // Shaded teeth are no redder than skin; a lip in shade always is.
    auto no_lip = [&](Chroma m) {
        return m.r < 0.72f * lit.r || m.y < 0.42f * lit.y || (m.r < 1.15f * lit.r && m.y < 0.8f * lit.y);
    };
    // A narrow opening with nothing but lip in it is the net's mistake.
    float seen = 0.f, looked = 0.f;
    for (int c = 0; c < kCols; ++c) {
        if (gap[c] < 0.5f * ppmm) continue;
        float q[2];
        at(X[c], seam[c], q);
        looked += 1.f;
        bool open = false;
        for (int k = -3; k <= 3; ++k)
            open |= no_lip(patch_color(px, q[0] + vx * (float)k * 0.4f * ppmm, q[1] + vy * (float)k * 0.4f * ppmm, 0.15f * ppmm));
        seen += open ? 1.f : 0.f;
    }
    float real = std::max(smooth01(seen / std::max(looked, 1.f) / 0.3f),
                                smooth01((*std::max_element(gap, gap + kCols) / ppmm - 3.f) / 1.5f));
    if (looked > 0.f) for (float& g : gap) g *= real;

    // The seam: darker than what is just above and below it. Facing the camera
    // the net knows best where to look; on a fast or far turn it draws the mouth
    // millimetres off, while ARKit's mesh, fitted to depth, stays in place. So a
    // line may run near either, and may cross from one to the other.
    constexpr int kSeam = 56;                             // ±7 mm around the middle of the two
    float mesh_x[17], mesh_y[17], shift[kCols];
    for (int i = 0; i < 17; ++i) {
        const float dx = mesh[i][0] - A[0], dy = mesh[i][1] - A[1];
        mesh_x[i] = i ? std::max(dx * ux + dy * uy, mesh_x[i - 1] + 1e-2f) : dx * ux + dy * uy;
        mesh_y[i] = dx * vx + dy * vy;
    }
    for (int c = 0; c < kCols; ++c) {
        limit[c] = kSeam;
        shape[c] = 0.f;
        const float ark = interp(mesh_x, mesh_y, 17, X[c]), middle = 0.5f * (seam[c] + ark);
        shift[c] = middle;
        float y[kSeam + 13];
        for (int h = 0; h < kSeam + 13; ++h) {
            float q[2];
            at(X[c], middle + (float)(h - kSeam / 2 - 6) * kStep * ppmm, q);
            y[h] = patch_color(px, q[0], q[1], 0.2f * ppmm).y;
        }
        const float open = smooth01((gap[c] / ppmm - 1.5f) / 1.5f);   // a dark opening is not a line
        for (int h = 0; h <= kSeam; ++h) {
            const float around = std::max(0.5f * (y[h] + y[h + 12]), 8.f), here = middle + (float)(h - kSeam / 2) * kStep * ppmm;
            const float net = (here - seam[c]) / ppmm, mm = (here - ark) / ppmm;
            const float d2 = open > 0.f ? net * net : std::min(net * net, mm * mm + 0.5f);
            cost[c][h] = -3.f * (1.f - open) * (1.f - y[h + 6] / around) + 0.03f * d2 * (1.f + 8.f * open);
        }
    }
    best_path(cost, limit, shape, 0.03f, path);
    for (int c = 0; c < kCols; ++c) {
        const float found = shift[c] + (path[c] - (float)(kSeam / 2)) * kStep * ppmm;
        // A mouth drawn well off its place takes its borders along.
        const float off = found - seam[c];
        shift[c] = off - std::clamp(off, -2.f * ppmm, 2.f * ppmm);
        seam[c] = found;
    }
    for (int c = 0; c < kCols; ++c) {
        float carry = 0.f;
        for (int k = -4; k <= 4; ++k) carry += shift[std::clamp(c + k, 0, kCols - 1)] / 9.f;
        for (int l = 0; l < 2; ++l) line[0][l][c] += carry;
    }

    // An open mouth: the net's inner lines lag behind it. From them the opening
    // grows over what is plainly no lip — teeth, grayer than the wearer's skin,
    // and the dark behind them — so neither is ever painted.
    {
        float edge[2][kCols];
        // A mouth just opening shows only a red dark, wider than the line between
        // closed lips and well below the lower lip's own brightness.
        const bool unsure = real < 0.5f;
        float lip_luma = 0.f;
        for (int c = kCols * 3 / 10; c < kCols * 7 / 10; ++c) {
            float q[2];
            at(X[c], seam[c] + 0.75f * (line[0][1][c] - seam[c]), q);
            lip_luma += patch_color(px, q[0], q[1], 0.3f * ppmm).y / (float)(kCols * 7 / 10 - kCols * 3 / 10);
        }
        const float dark = unsure ? std::min(0.62f * lit.y, 0.75f * lip_luma) : 0.f;
        for (int l = 0; l < 2; ++l) {
            const float dir = l ? 1.f : -1.f;
            for (int c = 0; c < kCols; ++c) {
                const float from = seam[c] + dir * 0.5f * gap[c];
                const float room = std::fabs(line[0][l][c] - from) / ppmm - 1.5f;   // some lip is always left
                float grown = 0.f;
                for (float d = 0.f; d < std::min(room, 5.f); d += kStep) {
                    float q[2];
                    at(X[c], from + dir * (d + 0.5f * kStep) * ppmm, q);
                    const Chroma m = patch_color(px, q[0], q[1], 0.15f * ppmm);
                    if (no_lip(m) || m.y < dark) grown = d + kStep;
                    else if (d > grown + 0.75f) break;
                }
                // Past the front teeth the cheek's shadow looks the same.
                const float t = X[c] / W;
                edge[l][c] = grown * ppmm * smooth01((std::min(t, 1.f - t) - 0.08f) / 0.15f);
            }
            for (int pass = 0; pass < 2; ++pass) {
                float was = edge[l][0];
                for (int c = 1; c + 1 < kCols; ++c) {
                    const float v = 0.25f * was + 0.5f * edge[l][c] + 0.25f * edge[l][c + 1];
                    was = edge[l][c];
                    edge[l][c] = v;
                }
            }
        }
        // Lips that look closed so far are open only where something wide shows.
        if (unsure) {
            float wide = 0.f;
            for (int c = kCols / 4; c < kCols * 3 / 4; ++c)
                wide += edge[0][c] + edge[1][c] > 1.3f * ppmm ? 1.f / (float)(kCols * 3 / 4 - kCols / 4) : 0.f;
            real = smooth01((wide - 0.15f) / 0.25f);
        }
        for (int c = 1; c + 1 < kCols; ++c) {
            gap[c] += (edge[0][c] + edge[1][c]) * real;
            seam[c] += 0.5f * (edge[1][c] - edge[0][c]) * real;
        }
    }

    // True millimetres in from the nearer corner, along the seam.
    float along[kCols];
    MouthRuler ruler;
    for (int i = 0; i < 17; ++i) ruler.set(i, (mesh[i][0] - A[0]) * ux + (mesh[i][1] - A[1]) * uy, rim[i], rim[i ? i - 1 : 0]);
    for (int c = 0; c < kCols; ++c) along[c] = ruler.at(X[c]) - ruler.at(0.f);
    auto inward = [&](int c) { return std::min(along[c], along[kCols - 1] - along[c]); };

    const float open = *std::max_element(gap, gap + kCols) / ppmm;
    float lip_y[2][kCols];                                // borders, heights over the corner line
    for (int l = 0; l < 2; ++l) {
        const float dir = l ? 1.f : -1.f;
        // This lip's color against its skin, from the middle of the mouth. The net's
        // border may lie on skin, so lip is what is next to the seam.
        Chroma lip, skin;
        float n = 0.f;
        for (int c = kCols * 3 / 10; c < kCols * 7 / 10; ++c) {
            const float from = seam[c] + dir * 0.5f * gap[c];
            const float h = std::clamp(dir * (line[0][l][c] - from), 2.f * ppmm, (l ? 9.f : 5.f) * ppmm);
            for (float k : {0.35f, 0.5f, 0.65f}) {
                float q[2];
                at(X[c], from + dir * h * k, q);
                lip = lip + patch_color(px, q[0], q[1], 0.3f * ppmm);
                at(X[c], line[0][l][c] + dir * (2.f + 3.f * k) * ppmm, q);
                skin = skin + patch_color(px, q[0], q[1], 0.3f * ppmm);
                n += 1.f;
            }
        }
        const Chroma step = (lip + skin * -1.f) * (1.f / n);
        const float apart2 = step.r * step.r + step.b * step.b;
        const float clear = smooth01((std::sqrt(apart2) - 0.012f) / 0.03f);
        // An upper lip blends into the skin above it; the landmarks know its bow.
        const float pull = l ? 0.01f : 0.12f;
        static float gain[kCols][kMaxSteps];              // lip inside a border here, skin beyond it
        for (int c = 0; c < kCols; ++c) {
            const float base = seam[c] + dir * 0.5f * gap[c];
            // The reach is square to the seam; columns cut a steep one at a slant.
            const int c0 = std::max(c - 2, 0), c1 = std::min(c + 2, kCols - 1);
            const float slope = (seam[c1] - seam[c0]) / (X[c1] - X[c0]);
            const float reach = lip_reach_mm(l == 0, inward(c), open) * std::min(std::sqrt(1.f + slope * slope), 2.f);
            const float want = std::clamp(dir * (line[0][l][c] - base) / ppmm, 0.f, reach) / kStep;
            shape[c] = want;
            // One row more than any lip needs above the skin sample.
            constexpr int kRows = kMaxSteps + 12;
            float is_lip[kRows];
            limit[c] = std::clamp((int)std::min(reach / kStep, want + 10.f), 0, kMaxSteps - 1);
            // Skin just outside the landmarks' border here, in this column's own light.
            Chroma here;
            for (int k = 0; k < 6; ++k) {
                float q[2];
                at(X[c], base + dir * (std::max(want, dir * (line[0][l][c] - base) / ppmm / kStep) * kStep + 1.75f + 0.5f * (float)k) * ppmm, q);
                here = here + patch_color(px, q[0], q[1], 0.3f * ppmm) * (1.f / 6.f);
            }
            for (int h = 0; h < kRows; ++h) {
                Chroma m;
                for (int t = -1; t <= 1; ++t) {
                    float q[2];
                    at(X[c] + (float)t * 0.6f * ppmm, base + dir * ((float)h + 0.5f) * kStep * ppmm, q);
                    m = m + patch_color(px, q[0], q[1], 0.25f * ppmm) * (1.f / 3.f);
                }
                const float k = ((m.r - here.r) * step.r + (m.b - here.b) * step.b) / std::max(apart2, 1e-6f);
                is_lip[h] = std::clamp(k, -0.2f, 1.2f) - 0.35f;   // the last, palest vermilion is lip too
            }
            // Reward lip inside the border and skin in the 3 mm beyond it.
            float inside = 0.f, beyond = 0.f;
            for (int h = 0; h < 12; ++h) beyond += is_lip[h];
            for (int h = 0; h <= limit[c]; ++h) {
                gain[c][h] = inside - beyond;
                inside += is_lip[h];
                beyond += is_lip[h + 12 < kRows ? h + 12 : kRows - 1] - is_lip[h];
            }
        }
        // The net knows the bow of the upper lip but not how tall it is: on a still
        // face its line wanders by millimetres. The pixels set one height for all of it.
        if (l == 0) {
            float best = 1e30f, tall = 1.f;
            for (float k = 0.5f; k < 1.31f; k += 0.02f) {
                float v = 0.f;
                for (int c = kCols / 5; c < kCols * 4 / 5; ++c) {
                    const float h = std::min(shape[c] * k, (float)limit[c]);
                    const int h0 = std::min((int)h, std::max(limit[c] - 1, 0)), h1 = std::min(h0 + 1, limit[c]);
                    v -= gain[c][h0] + (gain[c][h1] - gain[c][h0]) * (h - (float)h0);
                }
                v = 0.25f * clear * v + 12.f * (k - 1.f) * (k - 1.f);
                if (v < best) { best = v; tall = k; }
            }
            for (float& h : shape) h *= tall;
        }
        for (int c = 0; c < kCols; ++c)
            for (int h = 0; h <= limit[c]; ++h) {
                const float d = (float)h - shape[c];
                cost[c][h] = -0.25f * clear * gain[c][h] + (pull + 0.05f * (1.f - clear)) * d * d;
            }
        best_path(cost, limit, shape, l ? 1.2f : 4.f, path);
        // Borders bend, they do not kink.
        for (int pass = 0; pass < (l ? 3 : 5); ++pass) {
            float was = path[0];
            for (int c = 1; c + 1 < kCols; ++c) {
                const float v = 0.25f * was + 0.5f * path[c] + 0.25f * path[c + 1];
                was = path[c];
                path[c] = v;
            }
        }
        // Toward its corners a lip only thins.
        constexpr int kThin = kCols * 3 / 10;
        for (int end = 0; end < 2; ++end) {
            auto from_corner = [&](int k) -> float& { return path[end ? kCols - 1 - k : k]; };
            const float full = from_corner(kThin);
            for (int k = kThin; k > 0; --k) {
                from_corner(k - 1) = std::min(from_corner(k - 1), from_corner(k));
                if (l == 0) from_corner(k - 1) = std::min(from_corner(k - 1), full * std::pow((float)(k - 1) / (float)kThin, 0.65f));
            }
        }
        for (int c = 0; c < kCols; ++c)
            lip_y[l][c] = seam[c] + dir * (0.5f * gap[c] + path[c] * kStep * ppmm);
    }

    for (int j = 0; j < kLipPts; ++j) {
        const float x = W * lip_column(j);
        const float s = interp(X, seam, kCols, x), g = 0.5f * interp(X, gap, kCols, x);
        for (int l = 0; l < 2; ++l) {
            const bool end = j == 0 || j == kLipPts - 1;
            at(x, end ? s : interp(X, lip_y[l], kCols, x), out[0][l][j]);
            at(x, end ? s : s + (l ? g : -g), out[1][l][j]);
        }
    }
}

// Sigma (px) of the blur on the sharpest edges in a box: blurring an edge again
// weakens a soft one less than a sharp one, by a ratio that gives the sigma.
float edge_blur(const ArkitPixels& px, int x0, int y0, int x1, int y1) {
    x0 = std::max(x0, 4); y0 = std::max(y0, 4);
    x1 = std::min(x1, px.w - 5); y1 = std::min(y1, px.h - 5);
    if (x1 - x0 < 16 || y1 - y0 < 16) return 0.f;
    const float again = 1.5f;
    float g[4], sum = 0.f;
    for (int i = 0; i < 4; ++i) { g[i] = std::exp(-0.5f * (float)(i * i) / (again * again)); sum += (i ? 2.f : 1.f) * g[i]; }
    for (float& v : g) v /= sum;
    auto green = [&](int x, int y) { return (float)px.data[(size_t)y * (size_t)px.stride + (size_t)x * (size_t)px.bpp + 1]; };
    static std::vector<std::pair<float, float>> edges;    // strength, ratio
    edges.clear();
    for (int y = y0; y <= y1; y += 2)
        for (int x = x0; x <= x1; ++x)
            for (int axis = 0; axis < 2; ++axis) {
                const int dx = axis ? 0 : 1, dy = 1 - dx;
                const float d = green(x + dx, y + dy) - green(x - dx, y - dy);
                if (std::fabs(d) < 24.f) continue;
                float s = 0.f;                            // the same slope after the second blur
                for (int i = -3; i <= 3; ++i)
                    s += g[std::abs(i)] * (green(x + (i + 1 > 3 ? 4 : i + 1) * dx, y + (i + 1 > 3 ? 4 : i + 1) * dy)
                                           - green(x + (i - 1 < -3 ? -4 : i - 1) * dx, y + (i - 1 < -3 ? -4 : i - 1) * dy));
                if (std::fabs(s) > 1.f) edges.push_back({std::fabs(d), std::fabs(d / s)});
            }
    if (edges.size() < 40) return 0.f;
    // The strongest tenth, then their median ratio.
    const size_t top = std::max<size_t>(edges.size() / 10, 40);
    std::nth_element(edges.begin(), edges.begin() + (long)top - 1, edges.end(), std::greater<>());
    edges.resize(top);
    std::nth_element(edges.begin(), edges.begin() + (long)top / 2, edges.end(),
                     [](const auto& a, const auto& b) { return a.second < b.second; });
    const float r = edges[top / 2].second;
    return r > 1.02f ? std::clamp(again / std::sqrt(r * r - 1.f), 0.4f, 6.f) : 6.f;
}

// Fills f->lips and f->brows. Points become 3D at the depth of the mesh under
// them; what the filter sees is then only their motion on the face, because
// head motion lives in the transform.
template <class ToFrame>
void measure_features(ARKitFace3D* f, const Cam& cam, const ArkitPixels& px, ToFrame to_frame, float dt) {
    static float at[ARKIT_NPTS][2];
    for (int i = 0; i < ARKIT_NPTS; ++i) cam.to_px(vert(*f, i), at[i][0], at[i][1]);
    auto surface = [&](float x, float y) {
        V3 acc;
        float wsum = 0.f;
        for (int i = 0; i < ARKIT_NPTS; ++i) {
            const float dx = at[i][0] - x, dy = at[i][1] - y, d2 = dx * dx + dy * dy;
            if (d2 > 1600.f) continue;
            const float w = 1.f / (d2 + 4.f);
            acc = acc + vert(*f, i) * (w * w);
            wsum += w * w;
        }
        return wsum > 0.f ? acc * (1.f / wsum) : v3(0.f, 0.f, 0.05f);
    };
    int slot = 0;
    auto store = [&](const float p[2], float out[3]) {
        const V3 v = g.feature[slot++].step(lift(cam, p[0], p[1], surface(p[0], p[1])), dt);
        out[0] = v.x; out[1] = v.y; out[2] = v.z;
    };
    // The net's left and right swap on a mirrored buffer; ours follow the mesh.
    float a[2], b[2], ra[2] = {}, rb[2] = {};
    to_frame(33, a); to_frame(263, b);
    cam.to_px(vert(*f, kArkitUpper[0][0]), ra[0], ra[1]);
    cam.to_px(vert(*f, kArkitUpper[1][0]), rb[0], rb[1]);
    const bool mirrored = (a[0] < b[0]) != (ra[0] < rb[0]);
    const float ppmm = std::hypot(rb[0] - ra[0], rb[1] - ra[1])
                     / std::max(length(vert(*f, kArkitUpper[0][0]) - vert(*f, kArkitUpper[1][0])) * 1e3f, 1.f);

    float mp[2][2][kMpLipPts][2], lip[2][2][kLipPts][2];
    for (int ring = 0; ring < 2; ++ring)
        for (int l = 0; l < 2; ++l)
            for (int j = 0; j < kMpLipPts; ++j)
                to_frame(kMpLips[ring][l][mirrored ? kMpLipPts - 1 - j : j], mp[ring][l][j]);
    float mesh_seam[17][2], rim[17][3];
    for (int i = 0; i < 17; ++i) {
        // The lower rim has more points; take its counterpart by position along it.
        const float at_lower = (float)i / 16.f * 20.f;
        const int j = std::min((int)at_lower, 19);
        const V3 lo = vert(*f, kArkitMouthLower[j]) + (vert(*f, kArkitMouthLower[j + 1]) - vert(*f, kArkitMouthLower[j])) * (at_lower - (float)j);
        const V3 m = (vert(*f, kArkitMouthUpper[i]) + lo) * 0.5f;
        rim[i][0] = m.x; rim[i][1] = m.y; rim[i][2] = m.z;
        cam.to_px(m, mesh_seam[i][0], mesh_seam[i][1]);
    }
    fit_lips(px, mp, ppmm, mesh_seam, rim, lip);
    for (int l = 0; l < 2; ++l)
        for (int j = 0; j < kLipPts; ++j) store(lip[0][l][j], f->lips.outer[l][j]);
    for (int l = 0; l < 2; ++l)
        for (int j = 0; j < kLipPts; ++j) store(lip[1][l][j], f->lips.inner[l][j]);
    f->lips.measured = true;

    for (int s = 0; s < 2; ++s)
        for (int l = 0; l < 2; ++l)
            for (int j = 0; j < kBrowPts; ++j) {
                float p[2];
                to_frame(kMpBrows[mirrored ? 1 - s : s][l][mirrored ? kBrowPts - 1 - j : j], p);
                store(p, f->brows.line[s][l][j]);
            }
    f->brows.measured = true;

    // Lashes, lids and brows are the sharpest things on a face.
    const int m = (int)(8.f * ppmm);
    const float eye_y = 0.5f * (ra[1] + rb[1]);
    f->blur_px = edge_blur(px, (int)std::min(ra[0], rb[0]) - m, (int)eye_y - 2 * m,
                           (int)std::max(ra[0], rb[0]) + m, (int)eye_y + m);
}

}  // namespace

void arkit_eyes_note_used(double t) { g_used_t.store(t); }
void arkit_eyes_set_mode(ArkitEyesMode mode) { g_mode.store((int)mode); }

void arkit_eyes_update(ARKitFace3D* f, const ArkitPixels& px) {
    if (!f) return;
    f->eyes.measured = false;
    f->eyes.weight[0] = f->eyes.weight[1] = 0.f;
    f->eyes.det_ms = 0.f;
    f->lips.measured = f->brows.measured = false;
    f->blur_px = 0.f;
    const auto mode = (ArkitEyesMode)g_mode.load();
    const double t = f->t;
    if (mode == ArkitEyesMode::Off) return;
    if (mode == ArkitEyesMode::Auto && std::fabs(t - g_used_t.load()) > 0.5) {
        g.last_t = -1.0;   // makeup off: forget the filters
        return;
    }
    if (!px.data || px.w != f->w || px.h != f->h || px.w <= 0 || px.h <= 0) return;
    if (!g.model.ensure()) return;
    if (!g.patch_ready) {
        build_patches(*f, g.patch);
        g.patch_ready = true;
    }
    const bool restart = g.last_t < 0.0 || t <= g.last_t || t - g.last_t > 0.3;
    const float dt = restart ? 1.f / 60.f : (float)(t - g.last_t);
    g.last_t = t;
    if (restart) { reset_eye(0); reset_eye(1); reset_features(); }

    Cam cam;
    cam.setup(*f);

    // Crop placement from ARKit's projected mesh: the landmark net was trained
    // on detector-shaped crops — 1.6× a face box a little higher than the
    // mesh (forehead included) — upright (roll from the outer eye corners).
    float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
    for (int i = 0; i < ARKIT_NPTS; ++i) {
        float x, y;
        if (!cam.to_px(vert(*f, i), x, y)) return;
        bx0 = std::min(bx0, x); bx1 = std::max(bx1, x);
        by0 = std::min(by0, y); by1 = std::max(by1, y);
    }
    const float cx = 0.5f * (bx0 + bx1), cy = 0.5f * (by0 + by1) - 0.05f * (by1 - by0);
    const float size = std::max(bx1 - bx0, by1 - by0) * 1.28f;
    float rx = 0.f, ry = 0.f, lx = 0.f, ly = 0.f;   // every vertex projected above
    cam.to_px(vert(*f, kArkitUpper[0][0]), rx, ry);
    cam.to_px(vert(*f, kArkitUpper[1][0]), lx, ly);
    const float roll = std::atan2(ly - ry, lx - rx);

    const auto t0 = std::chrono::steady_clock::now();
    sample_crop(px, cx, cy, size, roll, g.model.input.data());
    static float mesh[478 * 3];
    const bool found = g.model.run(mesh);
    f->eyes.det_ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!found) { reset_eye(0); reset_eye(1); reset_features(); return; }

    const float cr = std::cos(roll), sr = std::sin(roll);
    auto to_frame = [&](int landmark, float out[2]) {
        const float qx = mesh[landmark * 3] / (float)kCrop * size - 0.5f * size;
        const float qy = mesh[landmark * 3 + 1] / (float)kCrop * size - 0.5f * size;
        out[0] = cx + qx * cr - qy * sr;
        out[1] = cy + qx * sr + qy * cr;
    };
    measure_features(f, cam, px, to_frame, dt);

    // Lid contours in frame px.
    float lp[2][2][kMpPts][2];
    for (int m = 0; m < 2; ++m)
        for (int l = 0; l < 2; ++l)
            for (int j = 0; j < kMpPts; ++j) to_frame(kMpLid[m][l][j], lp[m][l][j]);
    // ARKit's rims in frame px; pair the net's eyes with ARKit's by image x
    // (mirror-proof: whichever way the buffer is flipped, left pairs left).
    float up[2][12][2], lo[2][14][2], ac[2][2] = {};
    for (int e = 0; e < 2; ++e) {
        for (int k = 0; k < 12; ++k) cam.to_px(vert(*f, kArkitUpper[e][k]), up[e][k][0], up[e][k][1]);
        for (int k = 0; k < 14; ++k) cam.to_px(vert(*f, kArkitLower[e][k]), lo[e][k][0], lo[e][k][1]);
        for (int k = 0; k < 12; ++k) { ac[e][0] += up[e][k][0] / 12.f; ac[e][1] += up[e][k][1] / 12.f; }
    }
    float mx[2] = {0.f, 0.f};
    for (int m = 0; m < 2; ++m)
        for (int j = 0; j < kMpPts; ++j) mx[m] += lp[m][0][j][0];
    const int pair_of[2] = {(ac[0][0] < ac[1][0]) == (mx[0] < mx[1]) ? 0 : 1,
                            (ac[0][0] < ac[1][0]) == (mx[0] < mx[1]) ? 1 : 0};

    // Rim vertices move only ACROSS the eye, onto the detected lids. Along it
    // the two models disagree by 2–8 px on where the corners are even when
    // the lid lines agree, so matching by arc length slid whole rims along
    // the lid by up to 4 mm; across is where ARKit is wrong — its rim rides
    // onto the lowered lid, and a closed eye's corners sit 3–4 mm below
    // ARKit's open almond.
    const float down[2] = {-std::sin(roll), std::cos(roll)};   // the upright face's image down
    V3 delta[2][kRim];
    for (int e = 0; e < 2; ++e) {
        const int m = pair_of[e];
        std::memcpy(f->eyes.lid2d[e], lp[m], sizeof(lp[m]));
        for (auto& d : delta[e]) d = V3{};
        // Sanity: the detected eye must match ARKit's in size and place.
        const float wa = std::hypot(up[e][11][0] - up[e][0][0], up[e][11][1] - up[e][0][1]);
        const float wm = std::hypot(lp[m][0][8][0] - lp[m][0][0][0], lp[m][0][8][1] - lp[m][0][0][1]);
        float mc[2] = {0.f, 0.f};
        for (int j = 0; j < kMpPts; ++j) { mc[0] += lp[m][0][j][0] / kMpPts; mc[1] += lp[m][0][j][1] / kMpPts; }
        const float off = std::hypot(mc[0] - ac[e][0], mc[1] - ac[e][1]);
        if (wa < 1.f || wm < 0.6f * wa || wm > 1.6f * wa || off > 0.6f * wa) { reset_eye(e); continue; }
        const float w = smooth01((facing(*f, cam, e) - 0.62f) / 0.15f);
        f->eyes.weight[e] = w;
        const float ppmm = wa / std::max(length(vert(*f, kArkitUpper[e][0]) - vert(*f, kArkitUpper[e][11])) * 1e3f, 1.f);
        auto move = [&](int slot, float x, float y) {
            const V3 v = vert(*f, rim_vertex(e, slot));
            const V3 target = g.filt[e][slot].step(lift(cam, x, y, v), dt);
            V3 d = target - v;
            const float dl = length(d);
            if (dl > 0.004f) d = d * (0.004f / dl);   // a wild contour never drags the lid far
            delta[e][slot] = d * w;
        };
        // The eye's own 2D frame: x along ARKit's corner-to-corner axis, y
        // across it toward the lower lid. Every interior rim vertex keeps its
        // x and takes the detected lid's height there (the lid line's nearest
        // crossing; past the detected corners, the corner's height) — one
        // direction for every vertex, so no loops. The corners — what the
        // landmark net is trained to find — go to the detected corners, their
        // slide along the axis capped at 3 mm.
        const float* O = up[e][0];
        const float ux = (up[e][11][0] - O[0]) / wa, uy = (up[e][11][1] - O[1]) / wa;
        float vx = -uy, vy = ux;
        if (vx * down[0] + vy * down[1] < 0.f) { vx = -vx; vy = -vy; }
        float lid[2][kMpPts][2];   // detected lids in the eye frame
        for (int l = 0; l < 2; ++l)
            for (int j = 0; j < kMpPts; ++j) {
                const float dx = lp[m][l][j][0] - O[0], dy = lp[m][l][j][1] - O[1];
                lid[l][j][0] = dx * ux + dy * uy;
                lid[l][j][1] = dx * vx + dy * vy;
            }
        auto height = [&lid](int l, float x, float y0) {
            float best = 0.f, bd = 1e30f;
            for (int j = 0; j + 1 < kMpPts; ++j) {
                const float x0 = lid[l][j][0], x1 = lid[l][j + 1][0];
                if ((x - x0) * (x - x1) > 0.f || x0 == x1) continue;
                const float y = lid[l][j][1] + (lid[l][j + 1][1] - lid[l][j][1]) * (x - x0) / (x1 - x0);
                if (std::fabs(y - y0) < bd) { bd = std::fabs(y - y0); best = y; }
            }
            if (bd < 1e30f) return best;
            const bool first = std::fabs(x - lid[l][0][0]) < std::fabs(x - lid[l][kMpPts - 1][0]);
            return lid[l][first ? 0 : kMpPts - 1][1];
        };
        float along[10], net[10], ark[10];
        for (int k = 0; k < 10; ++k) {
            const float dx = up[e][k + 1][0] - O[0], dy = up[e][k + 1][1] - O[1];
            along[k] = dx * ux + dy * uy;
            ark[k] = dx * vx + dy * vy;
            net[k] = height(0, along[k], ark[k]);
        }
        const float lean = lid_lean(px, O, ux, uy, vx, vy, along + 1, net + 1, ark + 1, 8, ppmm);
        g.lean[e] = g.lean[e] < 0.f ? lean : g.lean[e] + (lean - g.lean[e]) * (1.f - std::exp(-dt / 0.02f));
        for (int slot = 0; slot < kRim; ++slot) {
            const float* P = slot < 12 ? up[e][slot] : lo[e][slot - 11];
            const float dx = P[0] - O[0], dy = P[1] - O[1];
            float x = dx * ux + dy * uy;
            const float y = dx * vx + dy * vy;
            float ty;
            if (slot == 0 || slot == 11) {
                const float* C = lid[0][slot == 0 ? 0 : kMpPts - 1];
                x = std::clamp(C[0], x - 3.f * ppmm, x + 3.f * ppmm);
                ty = C[1];
            } else {
                ty = height(slot < 12 ? 0 : 1, x, y);
                if (slot < 12) ty += (y - ty) * g.lean[e];
            }
            ty = std::clamp(ty, y - 4.f * ppmm, y + 4.f * ppmm);
            move(slot, O[0] + ux * x + vx * ty, O[1] + uy * x + vy * ty);
        }
    }

    for (int e = 0; e < 2; ++e) {
        for (const SkinW& s : g.patch[e].skin) {
            V3 acc;
            float wsum = 0.f;
            for (int i = 0; i < s.n; ++i) { acc = acc + delta[e][s.j[i]] * s.w[i]; wsum += s.w[i]; }
            const V3 d = acc * (s.fall / std::max(wsum, 1e-12f));
            f->verts[s.v][0] += d.x; f->verts[s.v][1] += d.y; f->verts[s.v][2] += d.z;
        }
        for (int k = 0; k < kRim; ++k) {
            const int v = rim_vertex(e, k);
            f->verts[v][0] += delta[e][k].x; f->verts[v][1] += delta[e][k].y; f->verts[v][2] += delta[e][k].z;
        }
    }
    f->eyes.measured = true;
}

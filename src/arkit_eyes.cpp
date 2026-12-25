// arkit_eyes.cpp — the real eyelids on every ARKit frame (see arkit_eyes.h).
#include "arkit_eyes.h"
#include "arkit_cam.h"
#include "arkit_lips.h"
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

using namespace arkit;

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
const int kMpLips[2][2][kMpLipPts] = {
    {{61, 185, 40, 39, 37, 0, 267, 269, 270, 409, 291}, {61, 146, 91, 181, 84, 17, 314, 405, 321, 375, 291}},
    {{78, 191, 80, 81, 82, 13, 312, 311, 310, 415, 308}, {78, 95, 88, 178, 87, 14, 317, 402, 318, 324, 308}}};
const int kMpBrows[2][2][kBrowPts] = {
    {{70, 63, 105, 66, 107}, {46, 53, 52, 65, 55}},
    {{336, 296, 334, 293, 300}, {285, 295, 282, 283, 276}}};

// Rim slot k of eye e: 0..11 the upper rim (corners at 0 and 11), 12..23 the
// lower rim's interior vertices.
int rim_vertex(int e, int k) { return k < 12 ? kArkitUpper[e][k] : kArkitLower[e][k - 11]; }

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
constexpr int kFeaturePts = 4 * kBrowPts;
struct State {
    Model model;
    bool patch_ready = false;
    Patch patch[2];
    double last_t = -1.0;
    Euro3 filt[2][kRim];
    float lean[2] = {-1.f, -1.f};   // see lid_lean; < 0: start over
    Euro3 brow[kFeaturePts];
    LipTracker lips;
};
State g;
std::atomic<double> g_used_t{-1e30};
std::atomic<int> g_mode{(int)ArkitEyesMode::Auto};

void reset_eye(int e) { for (auto& f : g.filt[e]) f.init = false; g.lean[e] = -1.f; }
void reset_features() { for (auto& f : g.brow) f.init = false; g.lips.reset(); }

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
        const V3 v = g.brow[slot++].step(lift(cam, p[0], p[1], surface(p[0], p[1])), dt);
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

    LipLandmarks net;
    for (int ring = 0; ring < 2; ++ring)
        for (int l = 0; l < 2; ++l)
            for (int j = 0; j < kMpLipPts; ++j)
                to_frame(kMpLips[ring][l][mirrored ? kMpLipPts - 1 - j : j], net.p[ring][l][j]);
    g.lips.update(f, px, cam, net, dt);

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

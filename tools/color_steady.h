#pragma once
// color_steady — does makeup change color when the picture under it does not?
//
// Patches fixed to the wearer's face are averaged in the bare and in the made-up
// picture. From one frame to the next each patch's color moves by some amount in
// both; what the makeup moves more than the bare picture does is flicker.
#include "makeup/regions.h"
#include "generated/arkit_canonical.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

class ColorSteady {
public:
    // Levels of 255 beyond the bare picture's own change: while the light on the
    // patch stays, and while it changes: the room's, or because the head turns under
    // it. Lipstick deepens the lips' own shading, and a moving mouth shows other
    // parts of it.
    static constexpr float kStill = 0.5f, kMoving = 2.5f, kLipsStill = 1.f, kLipsMoving = 4.f;
    static constexpr float kNewLight = 2.f;    // levels the whole bare skin moves
    static constexpr float kTurn = 2.f;        // degrees from one frame to the next
    static constexpr float kMouth = 0.15f;     // mm either edge of a lip moves on the head, mean

    struct Rgb { float v[3] = {}; float n = 0.f; };
    using Sample = std::vector<Rgb>;           // one per patch, n = 0 where it is not seen

    ColorSteady() {
        // Centers and radii in mm on the canonical head; clear of eyes, brows and hair.
        static const struct { const char* name; float x, y, r; } kPatch[] = {
            {"forehead", 0.f, 57.f, 11.f},   {"cheek R", -40.f, -10.f, 12.f}, {"cheek L", 40.f, -10.f, 12.f},
            {"temple R", -55.f, 12.f, 9.f},  {"temple L", 55.f, 12.f, 9.f},   {"under eye R", -28.f, 6.f, 7.f},
            {"under eye L", 28.f, 6.f, 7.f}, {"nose", 0.f, 8.f, 8.f},         {"lip skin R", -34.f, -34.f, 9.f},
            {"lip skin L", 34.f, -34.f, 9.f}, {"chin", 0.f, -68.f, 10.f},     {"jaw R", -40.f, -56.f, 10.f},
            {"jaw L", 40.f, -56.f, 10.f}};
        for (const auto& p : kPatch) {
            names_.push_back(p.name);
            std::vector<int> tris;
            for (int t = 0; t < ARKIT_NTRI; ++t) {
                float x = 0.f, y = 0.f, z = 0.f;
                for (int k = 0; k < 3; ++k) {
                    const float* c = k_arkit_canonical[k_arkit_tris[t][k]];
                    x += c[0] / 3.f; y += c[1] / 3.f; z += c[2] / 3.f;
                }
                if (std::hypot(x - p.x, y - p.y) < p.r && z > 0.f) tris.push_back(t);
            }
            patches_.push_back(std::move(tris));
        }
        names_.push_back("upper lip");
        names_.push_back("lower lip");
        names_.push_back("whole skin");
    }

    // Which pixels belong to which patch on this frame.
    using Spans = std::vector<std::array<int, 3>>;                 // y, x0, x1
    struct Pose { float mv[16] = {}; bool lips = false; float line[4][kLipPts][3] = {}; };
    struct Areas { int w = 0; Pose pose; std::vector<Spans> spans; };
    Areas find(const ARKitFace3D& f) const {
        Areas a;
        a.w = f.w;
        a.spans.resize(patches_.size() + 2);
        float (&mv)[16] = a.pose.mv, m[16];
        mul(f.view, f.model, mv);
        mul(f.proj, mv, m);
        auto px = [&](const float* v, float* o) {
            const float cw = m[3] * v[0] + m[7] * v[1] + m[11] * v[2] + m[15];
            o[0] = ((m[0] * v[0] + m[4] * v[1] + m[8] * v[2] + m[12]) / cw * 0.5f + 0.5f) * (float)f.w;
            o[1] = (0.5f - (m[1] * v[0] + m[5] * v[1] + m[9] * v[2] + m[13]) / cw * 0.5f) * (float)f.h;
        };
        for (size_t p = 0; p < patches_.size(); ++p) {
            // Seen at too steep a slant, a patch is mostly the picture's edge.
            float front = 0.f, all = 0.f;
            for (int t : patches_[p]) {
                float q[3][2];
                float n[3], e0[3], e1[3];
                const float* v[3];
                for (int k = 0; k < 3; ++k) { v[k] = f.verts[k_arkit_tris[t][k]]; px(v[k], q[k]); }
                for (int k = 0; k < 3; ++k) { e0[k] = v[1][k] - v[0][k]; e1[k] = v[2][k] - v[0][k]; }
                for (int k = 0; k < 3; ++k) n[k] = e0[(k + 1) % 3] * e1[(k + 2) % 3] - e0[(k + 2) % 3] * e1[(k + 1) % 3];
                all += std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                front += mv[2] * n[0] + mv[6] * n[1] + mv[10] * n[2];   // toward a camera down −z
                fill(q[0], q[1], q[2], f.w, f.h, a.spans[p]);
            }
            if (front < 0.6f * all) a.spans[p].clear();
        }
        if (f.lips.measured) {
            a.pose.lips = true;
            std::memcpy(a.pose.line[0], f.lips.outer, sizeof(f.lips.outer));
            std::memcpy(a.pose.line[2], f.lips.inner, sizeof(f.lips.inner));
            // Moving fast, the mesh's chin slides under the lips: no skin patch reaches into them.
            float ring[2 * kLipPts][2], mid[2] = {};
            for (int l = 0; l < 2; ++l)
                for (int j = 0; j < kLipPts; ++j) {
                    float* q = ring[l ? 2 * kLipPts - 1 - j : j];
                    px(f.lips.outer[l][j], q);
                    for (int k = 0; k < 2; ++k) mid[k] += q[k] / (float)(2 * kLipPts);
                }
            const float clear = kLipClear * f.proj[5] * (float)f.h * 0.5f / std::max(-mv[14], 0.05f);
            for (auto& q : ring) {
                const float dx = q[0] - mid[0], dy = q[1] - mid[1], d = std::max(std::hypot(dx, dy), 1.f);
                q[0] += dx / d * clear; q[1] += dy / d * clear;
            }
            Spans inside;
            for (int i = 0; i < 2 * kLipPts; ++i) fill(mid, ring[i], ring[(i + 1) % (2 * kLipPts)], f.w, f.h, inside);
            std::vector<std::array<int, 2>> row((size_t)f.h, {f.w, 0});
            for (const auto& [y, x0, x1] : inside) { row[(size_t)y][0] = std::min(row[(size_t)y][0], x0); row[(size_t)y][1] = std::max(row[(size_t)y][1], x1); }
            for (size_t p = 0; p < patches_.size(); ++p) {
                Spans left;
                for (const auto& [y, x0, x1] : a.spans[p]) {
                    const auto [l0, l1] = row[(size_t)y];
                    if (l0 >= l1 || x1 <= l0 || x0 >= l1) { left.push_back({y, x0, x1}); continue; }
                    if (x0 < l0) left.push_back({y, x0, l0});
                    if (x1 > l1) left.push_back({y, l1, x1});
                }
                a.spans[p] = std::move(left);
            }
            for (int l = 0; l < 2; ++l) {
                float in[kLipPts][2], out[kLipPts][2];
                for (int j = 3; j < kLipPts - 3; ++j) {
                    float o[2], n[2];
                    px(f.lips.outer[l][j], o);
                    px(f.lips.inner[l][j], n);
                    for (int k = 0; k < 2; ++k) { out[j][k] = o[k] + 0.35f * (n[k] - o[k]); in[j][k] = o[k] + 0.65f * (n[k] - o[k]); }
                }
                for (int j = 3; j < kLipPts - 4; ++j) {
                    fill(out[j], out[j + 1], in[j], f.w, f.h, a.spans[patches_.size() + (size_t)l]);
                    fill(in[j], out[j + 1], in[j + 1], f.w, f.h, a.spans[patches_.size() + (size_t)l]);
                }
            }
        }
        return a;
    }

    Sample read(const Areas& a, const uint8_t* rgba) const {
        Sample s;
        for (size_t p = 0; p < a.spans.size(); ++p) {
            double sum[3] = {}, n = 0.0;
            for (const auto& [y, x0, x1] : a.spans[p]) {
                const uint8_t* q = rgba + ((size_t)y * (size_t)a.w + (size_t)x0) * 4;
                for (int x = x0; x < x1; ++x, q += 4) for (int c = 0; c < 3; ++c) sum[c] += q[c];
                n += x1 - x0;
            }
            Rgb r;
            if (n >= 60.0) { r.n = (float)n; for (int c = 0; c < 3; ++c) r.v[c] = (float)(sum[c] / n); }
            s.push_back(r);
        }
        return s;
    }

    // One series: a look, or its base alone.
    struct Series {
        std::string name;
        Pose pose;
        Sample bare, made;
        double t = 0.0;
        int frame = -1;
        std::vector<float> over;               // still pairs
        int moving = 0, faults = 0;
        float worst = 0.f;
        std::string where;
    };

    void add(Series& s, int frame, double t, const Areas& a, const Sample& bare, const Sample& made, bool verbose) const {
        if (s.frame >= 0 && t > s.t && t - s.t < 0.11) {
            const size_t skins = patches_.size();
            std::vector<std::array<float, 2>> moved(names_.size(), {-1.f, -1.f});   // bare, made; −1 not seen on both
            // The whole skin: the patches seen on both frames, so none coming into view shifts it.
            float whole[2][3] = {};
            int seen = 0;
            for (size_t p = 0; p < bare.size(); ++p) {
                if (!(bare[p].n > 0.f && s.bare[p].n > 0.f)) continue;
                float b[3], m[3];
                for (int c = 0; c < 3; ++c) { b[c] = bare[p].v[c] - s.bare[p].v[c]; m[c] = made[p].v[c] - s.made[p].v[c]; }
                moved[p] = {largest(b), largest(m)};
                if (p >= skins) continue;
                ++seen;
                for (int c = 0; c < 3; ++c) { whole[0][c] += b[c]; whole[1][c] += m[c]; }
            }
            if (seen) moved.back() = {largest(whole[0]) / (float)seen, largest(whole[1]) / (float)seen};
            const bool skin_moves = moved.back()[0] > kNewLight || turned(s.pose, a.pose) > kTurn;
            const bool lips_move = skin_moves || lips_moved(s.pose, a.pose) > kMouth;
            for (size_t p = 0; p < names_.size(); ++p) {
                const auto [b, m] = moved[p];
                if (b < 0.f) continue;
                const bool lip = p >= skins && p < bare.size(), moving = lip ? lips_move : skin_moves;
                const float over = m - b, past = over - (lip ? (moving ? kLipsMoving : kLipsStill) : moving ? kMoving : kStill);
                if (moving) ++s.moving; else s.over.push_back(over);
                if (past <= 0.f) continue;
                ++s.faults;
                char at[96];
                snprintf(at, sizeof(at), "f%04d %s: bare %.2f, made up %.2f%s", frame, names_[p].c_str(), (double)b, (double)m, moving ? " (moving)" : "");
                if (verbose) printf("  %-24s %s\n", s.name.c_str(), at);
                if (past > s.worst) { s.worst = past; s.where = at; }
            }
        }
        s.pose = a.pose; s.bare = bare; s.made = made; s.t = t; s.frame = frame;
    }

    // True when nothing passed the limits.
    static bool report(std::vector<Series>& all) {
        bool good = true;
        printf("%-24s %7s %7s %7s %7s %7s %7s  worst\n", "color change over bare", "median", "p95", "p99", "still", "moving", "faults");
        for (Series& s : all) {
            std::sort(s.over.begin(), s.over.end());
            auto at = [&](double q) { return s.over.empty() ? 0.0 : (double)s.over[(size_t)(q * (double)(s.over.size() - 1))]; };
            printf("%-24s %7.2f %7.2f %7.2f %7zu %7d %7d  %s\n", s.name.c_str(), at(0.5), at(0.95), at(0.99), s.over.size(), s.moving, s.faults, s.where.c_str());
            good &= s.faults == 0;
        }
        return good;
    }

private:
    static constexpr float kLipClear = 3e-3f;  // m

    static float largest(const float* c) { return std::max({std::fabs(c[0]), std::fabs(c[1]), std::fabs(c[2])}); }
    // Degrees the head turned against the camera.
    static float turned(const Pose& a, const Pose& b) {
        float trace = 0.f;
        for (int c = 0; c < 3; ++c) for (int r = 0; r < 3; ++r) trace += a.mv[c * 4 + r] * b.mv[c * 4 + r];
        return std::acos(std::clamp(0.5f * (trace - 1.f), -1.f, 1.f)) * 57.29578f;
    }
    static float lips_moved(const Pose& a, const Pose& b) {
        if (!a.lips || !b.lips) return 1e9f;
        float most = 0.f;
        for (int l = 0; l < 4; ++l) {
            float sum = 0.f;
            for (int j = 0; j < kLipPts; ++j) {
                const float *p = a.line[l][j], *q = b.line[l][j];
                sum += std::hypot(p[0] - q[0], p[1] - q[1], p[2] - q[2]);
            }
            most = std::max(most, sum / (float)kLipPts * 1e3f);
        }
        return most;
    }
    static void mul(const float* a, const float* b, float* o) {
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) {
                o[c * 4 + r] = 0.f;
                for (int k = 0; k < 4; ++k) o[c * 4 + r] += a[k * 4 + r] * b[c * 4 + k];
            }
    }
    static void fill(const float* a, const float* b, const float* c, int w, int h, Spans& out) {
        const float* v[3] = {a, b, c};
        const int y0 = std::max((int)std::ceil(std::min({a[1], b[1], c[1]}) - 0.5f), 0);
        const int y1 = std::min((int)std::ceil(std::max({a[1], b[1], c[1]}) - 0.5f), h);
        for (int y = y0; y < y1; ++y) {
            const float at = (float)y + 0.5f;
            float lo = 1e9f, hi = -1e9f;
            for (int k = 0; k < 3; ++k) {
                const float *p = v[k], *q = v[(k + 1) % 3];
                if ((p[1] <= at) == (q[1] <= at)) continue;
                const float x = p[0] + (q[0] - p[0]) * (at - p[1]) / (q[1] - p[1]);
                lo = std::min(lo, x); hi = std::max(hi, x);
            }
            const int x0 = std::max((int)std::ceil(lo - 0.5f), 0), x1 = std::min((int)std::ceil(hi - 0.5f), w);
            if (x1 > x0) out.push_back({y, x0, x1});
        }
    }

    std::vector<std::string> names_;
    std::vector<std::vector<int>> patches_;
};

// lip-check — how steadily and how well the painted lip border follows the
// wearer on a recorded capture. No GPU. Usage: docs/ARKIT_REPLAY_QA.md.
//
// Steadiness: every point of the border drawn on one frame is carried to the
// next by the skin under it (its own optical flow, not the measurement's), and
// its distance to the border drawn there is what the eye sees as swimming.
// Accuracy: distance to contours marked by hand.
#include "arkit_eyes.h"
#include "change_skin.h"
#include "makeup/capture.h"
#include "makeup/frame.h"
#include "paths.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using makeup::json;
constexpr int N = makeup::kLipSide;

const char* kUsage =
    "usage: lip-check <capture dir> [options]\n"
    "  --from N, --to N  only these frames, by number in fNNNN.jpg, into the statistics\n"
    "  --lines FILE      one JSON line per frame: the drawn border and the opening, px\n"
    "  --marked FILE     compare with borders marked by hand: {\"<frame>\": [[x, y], ...]}\n"
    "  --skin X          darken (-1) or lighten (1) the wearer's skin before measuring\n"
    "  --light X         the same room with X times the light\n"
    "  --verbose         every frame that moves more than 1 px\n";

[[noreturn]] void fail(const std::string& m) {
    fprintf(stderr, "lip-check: %s\n", m.c_str());
    exit(1);
}

struct P { float x = 0.f, y = 0.f; };
P operator+(P a, P b) { return {a.x + b.x, a.y + b.y}; }
P operator-(P a, P b) { return {a.x - b.x, a.y - b.y}; }
P operator*(P a, float s) { return {a.x * s, a.y * s}; }
float dot(P a, P b) { return a.x * b.x + a.y * b.y; }
float len(P a) { return std::hypot(a.x, a.y); }

// Brightness of a part of a picture.
struct Gray {
    int x0 = 0, y0 = 0, w = 0, h = 0;
    std::vector<float> v;
    float at(float x, float y) const {
        const float fx = std::clamp(x - (float)x0, 0.f, (float)w - 1.01f), fy = std::clamp(y - (float)y0, 0.f, (float)h - 1.01f);
        const int ix = (int)fx, iy = (int)fy;
        const float ax = fx - (float)ix, ay = fy - (float)iy;
        const float* p = &v[(size_t)iy * (size_t)w + (size_t)ix];
        return (p[0] * (1 - ax) + p[1] * ax) * (1 - ay) + (p[w] * (1 - ax) + p[w + 1] * ax) * ay;
    }
    Gray blurred(float sigma) const {
        Gray o = *this, t = *this;
        const int r = (int)std::ceil(2.5f * sigma);
        std::vector<float> k((size_t)r + 1);
        float sum = 0.f;
        for (int i = 0; i <= r; ++i) { k[(size_t)i] = std::exp(-0.5f * (float)(i * i) / (sigma * sigma)); sum += (i ? 2.f : 1.f) * k[(size_t)i]; }
        auto pass = [&](const Gray& a, Gray& b, int dx, int dy) {
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    float acc = 0.f;
                    for (int i = -r; i <= r; ++i)
                        acc += k[(size_t)std::abs(i)] * a.v[(size_t)std::clamp(y + i * dy, 0, h - 1) * (size_t)w + (size_t)std::clamp(x + i * dx, 0, w - 1)];
                    b.v[(size_t)y * (size_t)w + (size_t)x] = acc / sum;
                }
        };
        pass(*this, t, 1, 0);
        pass(t, o, 0, 1);
        return o;
    }
};

struct Shot {
    int number = 0;
    double t = 0.0;
    std::vector<P> mesh;                      // ARKit's own vertices, px
    std::vector<P> border[2], opening[2];     // drawn, [upper, lower], person's right to left
    float ppmm = 1.f;
    float turn[3] = {};                       // the face's forward, camera space
    float jaw = 0.f;
    Gray fine, coarse;
};

// Where the picture around p went, starting from `guess`; false when it cannot be told.
bool follow(const Gray& a, const Gray& b, P p, float radius, P& d) {
    constexpr int R = 8;
    const float s = radius / (float)R;
    float ref[2 * R + 1][2 * R + 1], gx[2 * R + 1][2 * R + 1], gy[2 * R + 1][2 * R + 1];
    float hxx = 1e-3f, hxy = 0.f, hyy = 1e-3f, mean = 0.f;
    for (int j = -R; j <= R; ++j)
        for (int i = -R; i <= R; ++i) {
            const P q = {p.x + (float)i * s, p.y + (float)j * s};
            ref[j + R][i + R] = a.at(q.x, q.y);
            gx[j + R][i + R] = 0.5f * (a.at(q.x + 1.f, q.y) - a.at(q.x - 1.f, q.y));
            gy[j + R][i + R] = 0.5f * (a.at(q.x, q.y + 1.f) - a.at(q.x, q.y - 1.f));
            mean += ref[j + R][i + R] / (float)((2 * R + 1) * (2 * R + 1));
            hxx += gx[j + R][i + R] * gx[j + R][i + R];
            hxy += gx[j + R][i + R] * gy[j + R][i + R];
            hyy += gy[j + R][i + R] * gy[j + R][i + R];
        }
    // A direction with next to no detail stays with the guess.
    const float soft = 0.002f * (hxx + hyy);
    hxx += soft; hyy += soft;
    const float det = hxx * hyy - hxy * hxy;
    if (det < 1e-3f) return false;
    P move = d;
    for (int it = 0; it < 12; ++it) {
        float other = 0.f, bx = 0.f, by = 0.f;
        static float cur[2 * R + 1][2 * R + 1];
        for (int j = -R; j <= R; ++j)
            for (int i = -R; i <= R; ++i) {
                cur[j + R][i + R] = b.at(p.x + (float)i * s + move.x, p.y + (float)j * s + move.y);
                other += cur[j + R][i + R] / (float)((2 * R + 1) * (2 * R + 1));
            }
        for (int j = 0; j <= 2 * R; ++j)
            for (int i = 0; i <= 2 * R; ++i) {
                const float e = (ref[j][i] - mean) - (cur[j][i] - other);
                bx += e * gx[j][i]; by += e * gy[j][i];
            }
        const P step = {(hyy * bx - hxy * by) / det, (hxx * by - hxy * bx) / det};
        move = move + step;
        if (len(step) < 0.01f) break;
    }
    if (len(move - d) > 3.f * radius) return false;
    d = move;
    return true;
}

// Signed distance from p to a line, along the line's own normal.
float distance(P p, const std::vector<P>& line) {
    float best = 1e9f, side = 1.f;
    for (size_t i = 0; i + 1 < line.size(); ++i) {
        const P ab = line[i + 1] - line[i], ap = p - line[i];
        const float t = std::clamp(dot(ap, ab) / std::max(dot(ab, ab), 1e-6f), 0.f, 1.f), d = len(ap - ab * t);
        if (d < best) { best = d; side = ab.x * ap.y - ab.y * ap.x < 0.f ? -1.f : 1.f; }
    }
    return side * best;
}

struct Pct { float med = 0.f, p95 = 0.f, max = 0.f; };
Pct percentiles(std::vector<float> v) {
    if (v.empty()) return {};
    std::sort(v.begin(), v.end());
    return {v[v.size() / 2], v[(v.size() * 95) / 100], v.back()};
}

void print(const char* what, const std::vector<float>& v, int frames, int untold) {
    const Pct p = percentiles(v);
    int jumps = 0;
    for (float d : v) jumps += d > 2.f;
    printf("  %-7s %4d frame pairs  median %.2f px  p95 %.2f px  max %.2f px  over 2 px %d of %zu (%d not comparable)\n",
           what, frames, (double)p.med, (double)p.p95, (double)p.max, jumps, v.size(), untold);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) { fputs(kUsage, stderr); return 2; }
    int from = 0, to = 1 << 30;
    std::string lines, marked;
    bool verbose = false;
    float skin = 0.f, light = 1.f;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) fail(a + " needs a value");
            return argv[++i];
        };
        if (a == "--from") from = atoi(value().c_str());
        else if (a == "--to") to = atoi(value().c_str());
        else if (a == "--lines") lines = value();
        else if (a == "--marked") marked = value();
        else if (a == "--skin") skin = (float)atof(value().c_str());
        else if (a == "--light") light = (float)atof(value().c_str());
        else if (a == "--verbose") verbose = true;
        else { fputs(kUsage, stderr); fail("unknown option " + a); }
    }
    const char* assets = getenv("PMS_ASSET_ROOT");
    pms_set_asset_root(assets ? assets : PMS_SOURCE_DIR);
    arkit_eyes_set_mode(ArkitEyesMode::Always);
    std::string err;
    const auto cap = makeup::Capture::open(argv[1], &err);
    if (!cap) fail(err);
    json truth = json::object();
    if (!marked.empty()) {
        std::ifstream in(marked);
        truth = json::parse(in, nullptr, false);
        if (!truth.is_object()) fail(marked + ": not a JSON object");
    }
    std::ofstream log;
    if (!lines.empty()) log.open(lines);

    makeup::Look look;
    look.lips.amount = 1.f;
    static makeup::FrameBuilder builder;
    Shot last;
    std::vector<float> still, moving, opening, ms, lip_ms, off;
    int still_n = 0, moving_n = 0, untold[2] = {}, told_marks = 0;
    for (int i = 0; i < (int)cap->frames().size(); ++i) {
        json rec;
        std::vector<float> verts;
        std::vector<uint8_t> jpeg;
        makeup::StudioFrame fr;
        static ARKitFace3D raw;
        if (!cap->read_raw(i, rec, verts, jpeg, &err)) fail(err);
        if (!makeup::face_from_record(rec, verts.empty() ? nullptr : verts.data(), fr.face, &err)) fail(err);
        fr.t = fr.face.t; fr.w = fr.face.w; fr.h = fr.face.h;
        raw = fr.face;
        fr.face.valid = false;                            // measured below, on the changed picture
        if (!makeup::decode_frame(jpeg.data(), jpeg.size(), fr, &err)) fail(err);
        fr.face = raw;
        if (skin != 0.f || light != 1.f) change_skin(fr.rgba.get(), (size_t)fr.w * (size_t)fr.h * 4, skin, light);
        ArkitPixels px;
        px.data = fr.rgba.get();
        px.w = fr.w; px.h = fr.h; px.stride = fr.w * 4; px.rgba = true;
        if (fr.face.valid) arkit_eyes_update(&fr.face, px);
        if (!fr.face.valid || !fr.face.lips.measured) { last = Shot{}; continue; }
        ms.push_back(fr.face.eyes.det_ms);
        lip_ms.push_back(fr.face.lips.ms);
        makeup::RenderOptions opt;
        opt.time_s = fr.t;
        builder.build(fr.face, look, opt, {fr.w, fr.h, false});
        const makeup::FrameUniforms& u = builder.u;

        Shot s;
        s.number = cap->frames()[(size_t)i].number;
        s.t = fr.t;
        s.ppmm = u.scale.x;
        s.jaw = raw.has_blend ? raw.blend[25] : 0.f;
        for (int a = 0; a < 3; ++a) s.turn[a] = u.mv[8 + a];
        for (int l = 0; l < 2; ++l)
            for (int j = 0; j < N; ++j) {
                const int k = l * N + (l ? N - 1 - j : j);
                s.border[l].push_back({u.lip_outer[k].x, u.lip_outer[k].y});
                s.opening[l].push_back({u.lip_inner[k].x, u.lip_inner[k].y});
            }
        for (int k = 0; k < ARKIT_NPTS; ++k) {
            const float *v = raw.verts[k], *m = u.mvp;
            const float w = m[3] * v[0] + m[7] * v[1] + m[11] * v[2] + m[15];
            s.mesh.push_back({((m[0] * v[0] + m[4] * v[1] + m[8] * v[2] + m[12]) / w * 0.5f + 0.5f) * (float)fr.w,
                              (0.5f - (m[1] * v[0] + m[5] * v[1] + m[9] * v[2] + m[13]) / w * 0.5f) * (float)fr.h});
        }
        Gray& g = s.fine;
        const int pad = (int)(14.f * s.ppmm);
        g.x0 = std::max((int)u.lip_box.x - pad, 0); g.y0 = std::max((int)u.lip_box.y - pad, 0);
        g.w = std::min((int)u.lip_box.z + pad, fr.w) - g.x0; g.h = std::min((int)u.lip_box.w + pad, fr.h) - g.y0;
        if (g.w < 32 || g.h < 32) { last = Shot{}; continue; }
        g.v.resize((size_t)g.w * (size_t)g.h);
        for (int y = 0; y < g.h; ++y)
            for (int x = 0; x < g.w; ++x) {
                const uint8_t* p = &fr.rgba[((size_t)(y + g.y0) * (size_t)fr.w + (size_t)(x + g.x0)) * 4];
                g.v[(size_t)y * (size_t)g.w + (size_t)x] = 0.3f * p[0] + 0.59f * p[1] + 0.11f * p[2];
            }
        s.coarse = g.blurred(4.f);
        s.fine = g.blurred(1.2f);

        if (log) {
            json o = {{"n", s.number}, {"t", s.t}, {"ppmm", s.ppmm}};
            for (int l = 0; l < 2; ++l)
                for (int j = 0; j < N; ++j) {
                    o["border"][(size_t)l].push_back({s.border[l][(size_t)j].x, s.border[l][(size_t)j].y});
                    o["opening"][(size_t)l].push_back({s.opening[l][(size_t)j].x, s.opening[l][(size_t)j].y});
                }
            log << o.dump() << "\n";
        }
        const bool counted = s.number >= from && s.number <= to;
        if (const auto it = truth.find(std::to_string(s.number)); it != truth.end() && counted) {
            std::vector<float> d;
            for (const auto& q : *it) {
                const P p = {q[0].get<float>(), q[1].get<float>()};
                d.push_back(std::min(std::fabs(distance(p, s.border[0])), std::fabs(distance(p, s.border[1]))) / s.ppmm);
            }
            const Pct p = percentiles(d);
            printf("  f%04d  %.2f mm median, %.2f mm p95, %.2f mm worst from the marked border\n", s.number, (double)p.med, (double)p.p95, (double)p.max);
            off.insert(off.end(), d.begin(), d.end());
            ++told_marks;
        }

        if (counted && !last.mesh.empty() && s.t > last.t && s.t - last.t < 0.1) {
            auto carried = [&](P p, P& d) {
                P guess;
                float sum = 0.f;
                for (int k = 0; k < ARKIT_NPTS; ++k) {
                    const P q = last.mesh[(size_t)k] - p;
                    const float d2 = dot(q, q);
                    if (d2 > 900.f) continue;
                    const float w = 1.f / (d2 + 9.f);
                    guess = guess + (s.mesh[(size_t)k] - last.mesh[(size_t)k]) * w;
                    sum += w;
                }
                if (sum <= 0.f) return false;
                d = guess * (1.f / sum);
                if (!follow(last.coarse, s.coarse, p, 16.f, d) || !follow(last.fine, s.fine, p, 10.f, d)) return false;
                P back = d * -1.f;
                if (!follow(s.fine, last.fine, p + d, 10.f, back)) return false;
                return len(back + d) < 0.7f;
            };
            std::vector<float> d, flow;
            int lost = 0;
            float worst = 0.f;
            int worst_l = 0, worst_j = 0;
            for (int l = 0; l < 2; ++l)
                for (int j = 1; j + 1 < N; ++j) {
                    P go;
                    const P p = last.border[l][(size_t)j];
                    if (!carried(p, go)) { ++lost; continue; }
                    const float e = std::fabs(distance(p + go, s.border[l]));
                    d.push_back(e);
                    flow.push_back(len(go));
                    if (e > worst) { worst = e; worst_l = l; worst_j = j; }
                }
            const float turned = std::acos(std::clamp(s.turn[0] * last.turn[0] + s.turn[1] * last.turn[1] + s.turn[2] * last.turn[2], -1.f, 1.f)) * 57.3f;
            const bool rest = !flow.empty() && percentiles(flow).p95 < 3.f && turned < 0.6f && std::fabs(s.jaw - last.jaw) < 0.02f;
            auto& to_list = rest ? still : moving;
            to_list.insert(to_list.end(), d.begin(), d.end());
            (rest ? still_n : moving_n) += 1;
            untold[rest ? 0 : 1] += lost;
            if (verbose && worst > 1.f)
                printf("  f%04d %s worst %.2f px at %s %d, median %.2f px, skin moved %.1f px\n", s.number, rest ? "still " : "moving", (double)worst,
                       worst_l ? "lower" : "upper", worst_j, (double)percentiles(d).med, (double)percentiles(flow).med);
        }
        last = std::move(s);
    }
    printf("%s\n", std::filesystem::path(argv[1]).filename().string().c_str());
    print("still", still, still_n, untold[0]);
    print("moving", moving, moving_n, untold[1]);
    if (told_marks) {
        const Pct p = percentiles(off);
        printf("  marked  %4d frames       median %.2f mm  p95 %.2f mm  max %.2f mm\n", told_marks, (double)p.med, (double)p.p95, (double)p.max);
    }
    printf("  cost    lips %.2f ms median, %.2f ms p95 (landmark model %.2f ms)\n", (double)percentiles(lip_ms).med,
           (double)percentiles(lip_ms).p95, (double)percentiles(ms).med);
    return 0;
}

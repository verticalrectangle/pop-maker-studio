// arkit-eyes-check — runs the eyelid measurement (src/arkit_eyes.cpp) over a
// recorded ARKit fixture, no GPU needed (Linux or Mac):
//
//   arkit-eyes-check <capture_dir> <out_dir> [--every N] [--frames i,j]
//                    [--assets <pms-ios Engine/EngineAssets>]
//
// Every record whose image is present is measured in order (the temporal
// filter runs in time; missing images restart it). Picked frames — every Nth,
// plus the middle settled frame of each condition in a guided capture — are
// written as fNNNN_eyes.png: ARKit's rims (yellow), the detected lids (green
// upper, cyan lower), the corrected rims (magenta). eyes.jsonl gets one line
// per measured frame: time, condition, detector ms, per-eye weight and rim
// displacement (mean / max mm), and the corrected rims in frame px. A guided
// capture also gets a per-condition table over its settled frames.
#include "arkit_eyes.h"
#include "paths.h"
#include "json.hpp"
#include "stb_image.h"
#include "stb_image_write.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

using json = nlohmann::json;

namespace {

[[noreturn]] void fail(const std::string& m) {
    fprintf(stderr, "arkit-eyes-check: %s\n", m.c_str());
    exit(1);
}

std::vector<float> floats(const json& j) {
    std::vector<float> v;
    for (const auto& x : j) v.push_back(x.get<float>());
    return v;
}

void mat4_mul(const float* a, const float* b, float* out) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            float acc = 0.f;
            for (int k = 0; k < 4; ++k) acc += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = acc;
        }
}

struct Proj {
    float mvp[16];
    float W, H;
    void px(const float* p, float& x, float& y) const {
        const float cx = mvp[0] * p[0] + mvp[4] * p[1] + mvp[8] * p[2] + mvp[12];
        const float cy = mvp[1] * p[0] + mvp[5] * p[1] + mvp[9] * p[2] + mvp[13];
        const float cw = mvp[3] * p[0] + mvp[7] * p[1] + mvp[11] * p[2] + mvp[15];
        x = (cx / cw * 0.5f + 0.5f) * W;
        y = (0.5f - cy / cw * 0.5f) * H;
    }
};

struct Rgb {
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    void line(float x0, float y0, float x1, float y1, const uint8_t c[3]) {
        const int n = (int)std::ceil(std::max(std::fabs(x1 - x0), std::fabs(y1 - y0)) * 2.f) + 1;
        for (int i = 0; i <= n; ++i) {
            const float t = (float)i / (float)n;
            const int x = (int)std::lround(x0 + (x1 - x0) * t - 0.5f);
            const int y = (int)std::lround(y0 + (y1 - y0) * t - 0.5f);
            if (x < 0 || y < 0 || x >= w || y >= h) continue;
            uint8_t* p = &px[((size_t)y * (size_t)w + (size_t)x) * 3];
            p[0] = c[0]; p[1] = c[1]; p[2] = c[2];
        }
    }
    void poly(const float (*p)[2], int n, const uint8_t c[3]) {
        for (int i = 0; i + 1 < n; ++i) line(p[i][0], p[i][1], p[i + 1][0], p[i + 1][1], c);
    }
};

void rims_px(const ARKitFace3D& f, const Proj& pr, int e, float up[12][2], float lo[14][2]) {
    for (int k = 0; k < 12; ++k) pr.px(f.verts[kArkitUpper[e][k]], up[k][0], up[k][1]);
    for (int k = 0; k < 14; ++k) pr.px(f.verts[kArkitLower[e][k]], lo[k][0], lo[k][1]);
}

// A guided capture labels every frame with its step's condition ("cond") and
// whether the step's lead-in was over ("settled"). The conditions in recorded
// order, each with its settled records whose image is on disk (the phone
// skips encodes under load; fixture subsets drop files).
std::vector<std::pair<std::string, std::vector<size_t>>> conditions(const std::string& dir,
                                                                     const std::vector<json>& recs) {
    std::vector<std::pair<std::string, std::vector<size_t>>> out;
    for (size_t i = 0; i < recs.size(); ++i) {
        const json& r = recs[i];
        if (!r.contains("cond") || !r.contains("img") || !r.value("settled", false)) continue;
        if (!std::ifstream(dir + "/" + r["img"].get<std::string>()).good()) continue;
        const std::string c = r["cond"].get<std::string>();
        auto it = std::find_if(out.begin(), out.end(), [&](const auto& p) { return p.first == c; });
        if (it == out.end()) {
            out.emplace_back(c, std::vector<size_t>{});
            it = out.end() - 1;
        }
        it->second.push_back(i);
    }
    return out;
}

struct Stat {                      // one frame's measurement, for the table
    bool measured = false;
    float weight[2] = {}, mean_mm[2] = {}, max_mm[2] = {};
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <capture_dir> <out_dir> [--every N] [--frames i,j] [--assets dir]\n", argv[0]);
        return 2;
    }
    const std::string dir = argv[1], out = argv[2];
    int every = 15;
    std::set<int> only;
    const char* home = getenv("HOME");
    std::string assets = std::string(home ? home : "") + "/dev/pms-ios/Engine/EngineAssets";
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--every" && i + 1 < argc) every = atoi(argv[++i]);
        else if (a == "--assets" && i + 1 < argc) assets = argv[++i];
        else if (a == "--frames" && i + 1 < argc) {
            const std::string list = argv[++i];
            for (size_t p = 0; p < list.size();) {
                const size_t q = list.find(',', p);
                only.insert(atoi(list.substr(p, q - p).c_str()));
                if (q == std::string::npos) break;
                p = q + 1;
            }
        } else fail("unknown argument " + a);
    }
    pms_set_asset_root(assets);
    arkit_eyes_set_mode(ArkitEyesMode::Always);

    std::ifstream in(dir + "/frames.jsonl");
    if (!in) fail("no frames.jsonl in " + dir);
    std::vector<json> recs;
    for (std::string line; std::getline(in, line);)
        if (!line.empty()) recs.push_back(json::parse(line));
    std::ofstream log(out + "/eyes.jsonl");
    if (!log) fail("cannot write " + out + "/eyes.jsonl");
    const auto conds = conditions(dir, recs);
    std::set<size_t> mids;                      // each condition's middle settled frame
    for (const auto& c : conds) mids.insert(c.second[c.second.size() / 2]);
    std::map<size_t, Stat> stats;

    static ARKitFace3D f, raw;
    int measured = 0, written = 0;
    std::vector<float> ms;
    for (size_t i = 0; i < recs.size(); ++i) {
        const json& r = recs[i];
        if (!r.contains("img")) continue;
        int w = 0, h = 0, n = 0;
        uint8_t* img = stbi_load((dir + "/" + r["img"].get<std::string>()).c_str(), &w, &h, &n, 3);
        if (!img) continue;
        f = ARKitFace3D{};
        f.valid = true;
        f.t = r.value("t", (double)i / 60.0);
        const auto v = floats(r["verts"]);
        if (v.size() != (size_t)ARKIT_NPTS * 3) fail("bad verts");
        std::copy(v.begin(), v.end(), &f.verts[0][0]);
        const auto m = floats(r["model"]), vw = floats(r["view"]), pj = floats(r["proj"]);
        std::copy(m.begin(), m.end(), f.model);
        std::copy(vw.begin(), vw.end(), f.view);
        std::copy(pj.begin(), pj.end(), f.proj);
        if (r.contains("eye_l") && r.contains("eye_r")) {
            const auto el = floats(r["eye_l"]), er = floats(r["eye_r"]);
            std::copy(er.begin(), er.end(), f.eyes.xform[0]);
            std::copy(el.begin(), el.end(), f.eyes.xform[1]);
            f.eyes.have_xform = true;
        }
        f.w = r.value("w", w);
        f.h = r.value("h", h);
        raw = f;
        ArkitPixels px;
        px.data = img; px.w = w; px.h = h; px.stride = w * 3; px.bpp = 3;
        arkit_eyes_update(&f, px);

        Proj pr;
        float mv[16];
        mat4_mul(f.view, f.model, mv);
        mat4_mul(f.proj, mv, pr.mvp);
        pr.W = (float)f.w; pr.H = (float)f.h;
        json rec = {{"i", i}, {"t", f.t}, {"measured", f.eyes.measured}, {"det_ms", f.eyes.det_ms}};
        if (r.contains("cond")) {
            rec["cond"] = r["cond"];
            rec["settled"] = r.value("settled", false);
        }
        Stat& st = stats[i];
        st.measured = f.eyes.measured;
        if (f.eyes.measured) {
            ++measured;
            ms.push_back(f.eyes.det_ms);
            json eyes = json::array();
            for (int e = 0; e < 2; ++e) {
                float sum = 0.f, mx = 0.f;
                for (int k = 0; k < 24; ++k) {
                    const int vi = k < 12 ? kArkitUpper[e][k] : kArkitLower[e][k - 11];
                    const float d = std::sqrt(std::pow(f.verts[vi][0] - raw.verts[vi][0], 2.f) +
                                              std::pow(f.verts[vi][1] - raw.verts[vi][1], 2.f) +
                                              std::pow(f.verts[vi][2] - raw.verts[vi][2], 2.f)) * 1e3f;
                    sum += d;
                    mx = std::max(mx, d);
                }
                float up[12][2], lo[14][2];
                rims_px(f, pr, e, up, lo);
                json jup = json::array(), jlo = json::array();
                for (auto& p : up) jup.push_back({p[0], p[1]});
                for (auto& p : lo) jlo.push_back({p[0], p[1]});
                eyes.push_back({{"weight", f.eyes.weight[e]}, {"mean_mm", sum / 24.f}, {"max_mm", mx},
                                {"upper_px", jup}, {"lower_px", jlo}});
                st.weight[e] = f.eyes.weight[e];
                st.mean_mm[e] = sum / 24.f;
                st.max_mm[e] = mx;
            }
            rec["eyes"] = eyes;
        }
        log << rec.dump() << "\n";

        const bool pick = only.empty() ? (every > 0 && (int)i % every == 0) || mids.count(i) > 0
                                       : only.count((int)i) > 0;
        if (pick) {
            Rgb canvas;
            canvas.w = w; canvas.h = h;
            canvas.px.assign(img, img + (size_t)w * (size_t)h * 3);
            const uint8_t yellow[3] = {255, 230, 0}, green[3] = {0, 255, 0}, cyan[3] = {0, 200, 255},
                          magenta[3] = {255, 0, 255};
            for (int e = 0; e < 2; ++e) {
                float up[12][2], lo[14][2];
                rims_px(raw, pr, e, up, lo);
                canvas.poly(up, 12, yellow);
                canvas.poly(lo, 14, yellow);
                if (f.eyes.measured) {
                    canvas.poly(f.eyes.lid2d[e][0], 9, green);
                    canvas.poly(f.eyes.lid2d[e][1], 9, cyan);
                    rims_px(f, pr, e, up, lo);
                    canvas.poly(up, 12, magenta);
                    canvas.poly(lo, 14, magenta);
                }
            }
            char name[64];
            snprintf(name, sizeof(name), "/f%04zu_eyes.png", i);
            stbi_write_png((out + name).c_str(), w, h, 3, canvas.px.data(), w * 3);
            ++written;
        }
        stbi_image_free(img);
    }
    std::sort(ms.begin(), ms.end());
    printf("arkit-eyes-check: %d frames measured, %d PNGs", measured, written);
    if (!ms.empty())
        printf(", detector median %.2f ms, p95 %.2f ms", ms[ms.size() / 2], ms[(ms.size() * 95) / 100]);
    printf("\n");
    // The phone's own cost: the capture records it per frame ("eyes_ms")
    // whenever a look was live.
    std::vector<float> phone;
    for (const json& r : recs)
        if (r.value("eyes_ms", 0.f) > 0.f) phone.push_back(r["eyes_ms"].get<float>());
    std::sort(phone.begin(), phone.end());
    if (!phone.empty())
        printf("  phone: eyelids measured on %zu frames, median %.2f ms, p95 %.2f ms\n", phone.size(),
               phone[phone.size() / 2], phone[(phone.size() * 95) / 100]);
    if (!conds.empty()) {
        // Settled frames only: the lead-in is the wearer reading the prompt.
        printf("  %-11s %6s %9s %13s %13s %8s %6s\n", "condition", "frames", "measured", "weight R/L",
               "shift mm R/L", "max p95", "frame");
        for (const auto& [cond, idx] : conds) {
            int n = 0, m = 0;
            double w[2] = {}, sh[2] = {};
            std::vector<float> mx;
            for (size_t i : idx) {
                const auto it = stats.find(i);
                if (it == stats.end()) continue;    // image failed to load
                ++n;
                if (!it->second.measured) continue;
                ++m;
                for (int e = 0; e < 2; ++e) {
                    w[e] += it->second.weight[e];
                    sh[e] += it->second.mean_mm[e];
                    mx.push_back(it->second.max_mm[e]);
                }
            }
            std::sort(mx.begin(), mx.end());
            const double k = std::max(m, 1);
            printf("  %-11s %6d %8.0f%% %6.2f/%-6.2f %6.2f/%-6.2f %8.2f  f%04zu\n", cond.c_str(), n,
                   100.0 * m / std::max(n, 1), w[0] / k, w[1] / k, sh[0] / k, sh[1] / k,
                   mx.empty() ? 0.f : mx[(mx.size() * 95) / 100], idx[idx.size() / 2]);
        }
    }
    return measured > 0 ? 0 : 1;
}

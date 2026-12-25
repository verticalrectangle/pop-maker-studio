// arkit_native_replay.mm — renders ARKit makeup looks through the real engine.
//
// Fixture mode: replays a fixture recorded on the phone — a guided capture
// (triple-tap in the record screen) or a flag (the flag button: the last 3 s)
// → Documents/arkit_capture_<ts>/ or arkit_flag_<ts>/: frames.jsonl + fNNNN.jpg.
// Every recorded ARFrame's own camera image is submitted with its own mesh,
// matrices, eye transforms, blendshapes and light estimate — exactly what the
// app submits — so the eyelids are measured on the same pixels and the PNGs
// show the look on the wearer's real face, in its real light. Options and file
// names are makeup-replay's, so tools/makeup_parity.py can compare the two.
//
//   arkit-native-replay <capture_dir> <out_dir> <look>[,<look>...]
//                       [--amount X=1] [--every N=15] [--frames a,b,...]
//                       [--raw] [--overlay] [--lids] [--time] [--faces FILE]
//
//   A look is an id or a JSON file. Writes <out_dir>/fNNNN[_<look>].png for
//   every Nth frame, the hardest frames (max blink, max jaw-open, max smile,
//   max head yaw) and, in a guided capture, each condition's middle settled
//   frame; --raw also writes the untouched frame as fNNNN_raw.png; --lids draws
//   the measured eyelids over the PNGs (green upper, cyan lower), so a wrong
//   eye is visibly either a wrong measurement (lines off the lids) or wrong
//   rendering (lines right, makeup off them); --time prints the makeup cost;
//   --faces draws the faces makeup-replay --faces measured instead of measuring
//   them here, which leaves only the renderers to differ.
//
// Synthetic mode: the canonical ARKit head over flat skin — neutral, blink,
// yaw — with every built-in look, the makeup commands and the renderer's
// invariants (CI-able, no capture needed; no eyelid measurement):
//
//   arkit-native-replay synth <out_dir>
//
//   PMS_CANONICAL_OBJ overrides tools/arkit_face_canonical.obj. Env as usual:
//   PMS_ASSET_ROOT (pms-ios Engine/EngineAssets), PMS_SHADER_DIR.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include <unistd.h>

#define Marker PMSCarbonAIFFMarker
#import <Metal/Metal.h>
#import <CoreVideo/CoreVideo.h>
#undef Marker

#include "../src/pms_engine.h"
#include "../src/metal_render.h"
#include "../src/arkit_face.h"
#include "../src/arkit_eyes.h"
#include "stb_image.h"
#include "stb_image_write.h"
#include "json.hpp"

using json = nlohmann::json;

extern int stbi_write_png_compression_level;

static int W = 1080, H = 1440;
static const std::string   g_state = "/tmp/pms-arkit-replay";   // the app's data directory
static pms_engine*         g_e = nullptr;
static id<MTLDevice>       g_dev = nil;
static id<MTLTexture>      g_target = nil;
static id<MTLCommandQueue> g_rq = nil;

// MediaPipe-order blendshape slots (pms-ios ARKitBlendshapes.swift).
enum { kBlinkL = 9, kBlinkR = 10, kJawOpen = 25, kSmileL = 44, kSmileR = 45 };

static void fail(const std::string& m) {
    fprintf(stderr, "arkit native replay: FAIL %s\n", m.c_str());
    exit(1);
}

static json cmd(const std::string& method, const json& params = json::object()) {
    json req = {{"id", "t"}, {"method", method}, {"params", params}};
    char* r = pms_command(g_e, req.dump().c_str());
    std::string out = r ? r : "";
    pms_free(r);
    json reply = json::parse(out, nullptr, false);
    if (reply.is_discarded()) fail(method + ": bad reply " + out);
    if (reply.contains("error")) fail(method + ": " + reply["error"].dump());
    return reply.value("result", json::object());
}

static void set_look(const std::string& look, double amount) {
    cmd("set_live_fx", {{"fx", json::array({{{"fx_type", "face_fx"},
                                              {"face_look", look},
                                              {"params", {{"face_amount", amount}}}}})}});
}

// Cost over the last frames, as the app reads it.
static void print_cost(const char* what) {
    const json m = cmd("fx_debug").value("makeup", json::object());
    printf("  %s, %d frames, median (p95) ms:", what, m.value("frames", 0));
    for (const char* k : {"cpu_ms", "bake_ms", "gpu_ms", "frame_gpu_ms"})
        if (m.contains(k)) printf("  %s %.2f (%.2f)", k, m[k].get<double>(), m[std::string(k) + "_p95"].get<double>());
    printf("\n");
}

static std::string face_status() {
    json d = cmd("fx_debug");
    auto stk = d.value("stack", json::array());
    return stk.empty() ? std::string() : stk[0].value("status", std::string());
}

static void make_target() {
    MTLTextureDescriptor* td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:(NSUInteger)W height:(NSUInteger)H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    g_target = [g_dev newTextureWithDescriptor:td];
}

struct Img { std::vector<uint8_t> px; };   // BGRA, W×H

static Img render() {
    if (pms_render(g_e, (__bridge void*)g_target, W, H) != 0) fail("render rc");
    pms_render_wait(g_e);
    id<MTLCommandBuffer> cb = [g_rq commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl synchronizeResource:g_target];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    Img im;
    im.px.resize((size_t)W * H * 4);
    [g_target getBytes:im.px.data() bytesPerRow:(NSUInteger)W * 4
            fromRegion:MTLRegionMake2D(0, 0, (NSUInteger)W, (NSUInteger)H) mipmapLevel:0];
    return im;
}

static void draw_line(Img& im, float x0, float y0, float x1, float y1, const uint8_t bgr[3]) {
    const int n = (int)std::ceil(std::max(std::fabs(x1 - x0), std::fabs(y1 - y0)) * 2.f) + 1;
    for (int i = 0; i <= n; ++i) {
        const float t = (float)i / (float)n;
        const int x = (int)std::lround(x0 + (x1 - x0) * t - 0.5f);
        const int y = (int)std::lround(y0 + (y1 - y0) * t - 0.5f);
        if (x < 0 || y < 0 || x >= W || y >= H) continue;
        uint8_t* p = im.px.data() + ((size_t)y * W + (size_t)x) * 4;
        p[0] = bgr[0]; p[1] = bgr[1]; p[2] = bgr[2];
    }
}

static void write_png(const std::string& path, const uint8_t* bgra) {
    std::vector<uint8_t> rgb((size_t)W * H * 3);
    for (size_t i = 0; i < (size_t)W * H; ++i) {
        rgb[i * 3 + 0] = bgra[i * 4 + 2];
        rgb[i * 3 + 1] = bgra[i * 4 + 1];
        rgb[i * 3 + 2] = bgra[i * 4 + 0];
    }
    if (!stbi_write_png(path.c_str(), W, H, 3, rgb.data(), W * 3)) fail("write " + path);
}

static CVPixelBufferRef make_frame() {
    NSDictionary* attrs = @{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
                             (id)kCVPixelBufferMetalCompatibilityKey: @YES };
    CVPixelBufferRef pb = NULL;
    CVPixelBufferCreate(kCFAllocatorDefault, (size_t)W, (size_t)H, kCVPixelFormatType_32BGRA,
                        (__bridge CFDictionaryRef)attrs, &pb);
    if (!pb) fail("pixel buffer alloc");
    return pb;
}

// RGB rows → the BGRA camera buffer (the app submits sRGB-encoded BGRA).
static void fill_rgb(CVPixelBufferRef pb, const uint8_t* rgb) {
    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t* dst = (uint8_t*)CVPixelBufferGetBaseAddress(pb);
    const size_t bpr = CVPixelBufferGetBytesPerRow(pb);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const uint8_t* s = rgb + ((size_t)y * W + x) * 3;
            uint8_t* q = dst + (size_t)y * bpr + (size_t)x * 4;
            q[0] = s[2]; q[1] = s[1]; q[2] = s[0]; q[3] = 255;
        }
    CVPixelBufferUnlockBaseAddress(pb, 0);
}

static std::vector<float> floats(const json& a) {
    std::vector<float> v;
    for (const auto& x : a) v.push_back(x.get<float>());
    return v;
}

static pms_arkit_light light_of(const json& rec) {
    pms_arkit_light l{};
    l.ambient_intensity = 1000.f;
    l.ambient_kelvin = 6500.f;
    if (!rec.contains("light")) return l;
    const json& j = rec["light"];
    l.ambient_intensity = j.value("ambient", 1000.f);
    l.ambient_kelvin = j.value("kelvin", 6500.f);
    if (j.contains("dir") && j.contains("sh")) {
        auto d = floats(j["dir"]);
        auto sh = floats(j["sh"]);
        for (int i = 0; i < 3 && i < (int)d.size(); ++i) l.primary_dir[i] = d[(size_t)i];
        for (int i = 0; i < 27 && i < (int)sh.size(); ++i) l.sh[i] = sh[(size_t)i];
        l.primary_intensity = j.value("intensity", 0.f);
        l.directional = 1;
    }
    return l;
}

struct Options {
    double amount = 1.0;
    int every = 15;
    std::set<int> only;
    bool raw = false, lids = false, time = false;
    std::string faces;
};

static int run_fixture(const std::string& dir, const std::string& out, const std::string& look_list, const Options& opt) {
    std::vector<std::pair<std::string, std::string>> looks;   // id, name for files
    for (size_t p = 0; p < look_list.size();) {
        const size_t q = std::min(look_list.find(',', p), look_list.size());
        const std::string arg = look_list.substr(p, q - p);
        p = q + 1;
        if (std::filesystem::path(arg).extension() != ".json") { looks.emplace_back(arg, arg); continue; }
        const json doc = json::parse(std::ifstream(arg), nullptr, false);
        if (doc.is_discarded()) fail(arg + ": not valid JSON");
        const std::string id = "replay-" + std::to_string(looks.size());
        cmd("makeup_put", {{"id", id}, {"look", doc}});
        looks.emplace_back(id, std::filesystem::path(arg).stem().string());
    }
    std::vector<json> recs;
    {
        std::ifstream in(dir + "/frames.jsonl");
        if (!in) fail("open " + dir + "/frames.jsonl");
        std::string line;
        while (std::getline(in, line)) {
            json r = json::parse(line, nullptr, false);
            if (!r.is_discarded() && r.contains("verts") && r.contains("img")) recs.push_back(std::move(r));
        }
    }
    if (recs.empty()) fail("no frames in " + dir);
    W = recs[0].value("w", 1080);
    H = recs[0].value("h", 1440);
    make_target();

    // The hardest frames always get a PNG, even between the every-N picks.
    auto bs = [](const json& r, int k) {
        const auto& b = r["blend"];
        return k < (int)b.size() ? b[(size_t)k].get<float>() : 0.f;
    };
    int best[4] = {0, 0, 0, 0};
    float score[4] = {-1.f, -1.f, -1.f, -1.f};
    for (int i = 0; i < (int)recs.size(); ++i) {
        const json& r = recs[(size_t)i];
        float s[4] = {std::max(bs(r, kBlinkL), bs(r, kBlinkR)), bs(r, kJawOpen),
                      std::max(bs(r, kSmileL), bs(r, kSmileR)),
                      std::fabs(r["model"][8].get<float>())};
        for (int k = 0; k < 4; ++k)
            if (s[k] > score[k]) { score[k] = s[k]; best[k] = i; }
    }
    // A guided capture labels frames with their step's condition; each
    // condition's middle settled frame (lead-in over) whose image is on disk
    // gets a PNG too.
    std::vector<std::pair<std::string, std::vector<int>>> conds;
    for (int i = 0; i < (int)recs.size(); ++i) {
        const json& r = recs[(size_t)i];
        if (!r.contains("cond") || !r.value("settled", false)) continue;
        if (!std::ifstream(dir + "/" + r["img"].get<std::string>()).good()) continue;
        const std::string c = r["cond"].get<std::string>();
        auto it = std::find_if(conds.begin(), conds.end(), [&](const auto& p) { return p.first == c; });
        if (it == conds.end()) {
            conds.emplace_back(c, std::vector<int>{});
            it = conds.end() - 1;
        }
        it->second.push_back(i);
    }
    auto number = [&](int i) { return atoi(recs[(size_t)i]["img"].get<std::string>().c_str() + 1); };
    std::set<int> picks, only = opt.only;
    if (!only.empty()) {
        for (int i = 0; i < (int)recs.size(); ++i) if (only.erase(number(i))) picks.insert(i);
        if (!only.empty()) fail("no frame f" + std::to_string(*only.begin()));
    } else {
        for (int i = 0; i < (int)recs.size(); i += std::max(opt.every, 1)) picks.insert(i);
        for (int k : best) picks.insert(k);
        for (const auto& c : conds) picks.insert(c.second[c.second.size() / 2]);
    }
    // Filters run in time, so a picked frame is reached through the ones before it.
    constexpr int kLead = 10;
    std::set<int> visit;
    for (int i : picks) for (int k = std::max(i - kLead, 0); k <= i; ++k) visit.insert(k);

    static ARKitFace3D face;
    std::ifstream given;
    if (!opt.faces.empty()) given.open(opt.faces, std::ios::binary);
    arkit_eyes_set_mode(ArkitEyesMode::Always);   // measure every frame, renderer or not
    CVPixelBufferRef pb = make_frame();
    int written = 0, measured = 0;
    std::vector<float> det_ms;
    for (int i : visit) {
        const json& r = recs[(size_t)i];
        int iw = 0, ih = 0, n = 0;
        std::string img = dir + "/" + r["img"].get<std::string>();
        uint8_t* rgb = stbi_load(img.c_str(), &iw, &ih, &n, 3);
        if (!rgb) continue;                       // encode skipped on the phone
        if (iw != W || ih != H) fail("frame size mismatch in " + img);
        fill_rgb(pb, rgb);
        auto v = floats(r["verts"]);
        auto m = floats(r["model"]), vw = floats(r["view"]), pj = floats(r["proj"]);
        auto bl = floats(r["blend"]);
        if (v.size() != 1220 * 3 || m.size() != 16 || vw.size() != 16 || pj.size() != 16)
            fail("bad record " + std::to_string(i));
        pms_arkit_light light = light_of(r);
        const double t = r.value("t", (double)i / 30.0);
        std::vector<float> el, er;
        if (r.contains("eye_l") && r.contains("eye_r")) { el = floats(r["eye_l"]); er = floats(r["eye_r"]); }
        const bool eyes = el.size() == 16 && er.size() == 16;
        // The app's order: the face (measured on these pixels) before its frame.
        if (given.is_open()) {
            int n = 0;
            if (!given.read((char*)&n, sizeof(n)) || !given.read((char*)&face, sizeof(face)) || n != number(i))
                fail(opt.faces + " does not hold these frames");
            arkit_face3d_submit(&face);
        } else {
            pms_submit_arkit_face_3d(g_e, v.data(), m.data(), vw.data(), pj.data(),
                                     eyes ? el.data() : nullptr, eyes ? er.data() : nullptr,
                                     bl.size() == 52 ? bl.data() : nullptr, &light, pb, t, 1, W, H);
        }
        pms_submit_camera_frame(g_e, pb, 0, t);
        const bool have = arkit_face3d_take(&face);
        if (have && face.eyes.measured) { ++measured; det_ms.push_back(face.eyes.det_ms); }
        char name[32];
        snprintf(name, sizeof(name), "/f%04d", number(i));
        for (const auto& look : looks) {
            set_look(look.first, opt.amount);
            Img im = render();
            if (!picks.count(i)) continue;
            const std::string st = face_status();
            if (st != "applied") fail(std::string(name) + ": face_fx status " + st);
            if (opt.lids && have && face.eyes.measured) {
                const uint8_t green[3] = {0, 255, 0}, cyan[3] = {255, 200, 0};
                for (int e = 0; e < 2; ++e)
                    for (int l = 0; l < 2; ++l)
                        for (int j = 0; j + 1 < 9; ++j)
                            draw_line(im, face.eyes.lid2d[e][l][j][0], face.eyes.lid2d[e][l][j][1],
                                      face.eyes.lid2d[e][l][j + 1][0], face.eyes.lid2d[e][l][j + 1][1],
                                      l == 0 ? green : cyan);
            }
            write_png(out + name + (looks.size() > 1 ? "_" + look.second : "") + ".png", im.px.data());
            ++written;
        }
        if (opt.raw && picks.count(i)) {
            const std::string path = out + name + "_raw.png";
            if (!stbi_write_png(path.c_str(), W, H, 3, rgb, W * 3)) fail("write " + path);
        }
        stbi_image_free(rgb);
    }
    CVPixelBufferRelease(pb);
    std::sort(det_ms.begin(), det_ms.end());
    printf("arkit native replay: %d frames, %d PNGs in %s (blink f%04d, jaw f%04d, smile f%04d, yaw f%04d)\n",
           (int)visit.size(), written, out.c_str(), number(best[0]), number(best[1]), number(best[2]), number(best[3]));
    if (!conds.empty()) {
        printf("  conditions:");
        for (const auto& c : conds) printf(" %s f%04d", c.first.c_str(), number(c.second[c.second.size() / 2]));
        printf("\n");
    }
    if (!det_ms.empty())
        printf("  eyelids measured on %d frames: detector median %.1f ms, p95 %.1f ms\n", measured,
               det_ms[det_ms.size() / 2], det_ms[(det_ms.size() * 95) / 100]);
    if (opt.time) print_cost("makeup");
    // The phone's own cost, recorded per frame while a look was live.
    std::vector<float> phone;
    for (const json& r : recs)
        if (r.value("eyes_ms", 0.f) > 0.f) phone.push_back(r["eyes_ms"].get<float>());
    std::sort(phone.begin(), phone.end());
    if (!phone.empty())
        printf("  phone: eyelids measured on %zu frames, median %.1f ms, p95 %.1f ms\n", phone.size(),
               phone[phone.size() / 2], phone[(phone.size() * 95) / 100]);
    return 0;
}

// ── synthetic canonical head ─────────────────────────────────────────────────
static void ident(float* m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1.f; }
static void mul(const float* a, const float* b, float* o) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            float acc = 0;
            for (int k = 0; k < 4; ++k) acc += a[k * 4 + r] * b[c * 4 + k];
            o[c * 4 + r] = acc;
        }
}

static int run_synth(const std::string& out) {
    W = 720; H = 1280;
    make_target();
    const char* op = getenv("PMS_CANONICAL_OBJ");
    std::string obj = op ? op : "tools/arkit_face_canonical.obj";
    static float verts[1220][3];
    {
        FILE* f = fopen(obj.c_str(), "r");
        if (!f) fail("open " + obj + " (run from the engine repo root or set PMS_CANONICAL_OBJ)");
        char line[256];
        int nv = 0;
        while (fgets(line, sizeof line, f) && nv < 1220) {
            if (line[0] != 'v' || line[1] != ' ') continue;
            float x, y, z;
            sscanf(line + 2, "%f %f %f", &x, &y, &z);
            verts[nv][0] = x * 1e-3f; verts[nv][1] = y * 1e-3f; verts[nv][2] = z * 1e-3f;
            ++nv;
        }
        fclose(f);
        if (nv != 1220) fail("canonical obj vertex count");
    }
    // Flat skin with fine deterministic texture (pigment must keep it).
    std::vector<uint8_t> rgb((size_t)W * H * 3);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            uint32_t h32 = (uint32_t)(x * 374761393u + y * 668265263u);
            h32 = (h32 ^ (h32 >> 13)) * 1274126177u;
            int n = (int)((h32 >> 8) & 0xff) / 16 - 8;
            const int base[3] = {214, 172, 156};
            for (int c = 0; c < 3; ++c)
                rgb[((size_t)y * W + x) * 3 + c] = (uint8_t)std::clamp(base[c] + n, 0, 255);
        }
    CVPixelBufferRef pb = make_frame();
    fill_rgb(pb, rgb.data());

    // Camera at the origin looking down -z; face 40 cm out.
    float model[16], view[16], proj[16];
    ident(view);
    ident(model); model[14] = -0.40f;
    memset(proj, 0, sizeof proj);
    const float fy = 1.f / tanf(42.f * (float)M_PI / 360.f);
    const float zn = 0.01f, zf = 10.f;
    proj[0] = fy * (float)H / (float)W; proj[5] = fy;
    proj[10] = zf / (zn - zf); proj[11] = -1.f; proj[14] = zn * zf / (zn - zf);
    pms_arkit_light light{};
    light.primary_dir[0] = -0.3f; light.primary_dir[1] = -0.6f; light.primary_dir[2] = -0.75f;
    light.primary_intensity = 1200.f; light.ambient_intensity = 1000.f;
    light.ambient_kelvin = 5500.f; light.directional = 1;
    float blend[52] = {};

    const int arcR[10] = {1100, 1099, 1098, 1097, 1096, 1095, 1094, 1093, 1092, 1091};
    const int arcL[10] = {1070, 1071, 1072, 1073, 1074, 1075, 1076, 1077, 1078, 1079};
    struct Frame { const char* tag; float blink_mm; float yaw; };
    const Frame frames[] = {{"neutral", 0.f, 0.f}, {"blink", 6.f, 0.f},
                            {"yaw", 0.f, 22.f * (float)M_PI / 180.f}};
    double t = 1.0;
    auto submit = [&](const float (*v)[3], const float* m, const float* b) {
        pms_submit_arkit_face_3d(g_e, &v[0][0], m, view, proj, nullptr, nullptr, b, &light,
                                 nullptr, t, 1, W, H);
        pms_submit_camera_frame(g_e, pb, 0, t);
        t += 0.5;   // longer than any filter remembers: each pose renders on its own
    };
    arkit_eyes_set_mode(ArkitEyesMode::Off);   // flat skin: no eyelids to measure
    auto pose = [&](const Frame& fr) {
        static float v2[1220][3];
        memcpy(v2, verts, sizeof v2);
        for (int e = 0; e < 2 && fr.blink_mm > 0.f; ++e)
            for (int k = 0; k < 10; ++k)
                v2[(e ? arcL : arcR)[k]][1] -=
                    fr.blink_mm * 1e-3f * sinf((float)M_PI * (float)(k + 1) / 11.f);
        float m2[16];
        memcpy(m2, model, sizeof m2);
        if (fr.yaw != 0.f) {
            float rot[16]; ident(rot);
            rot[0] = cosf(fr.yaw); rot[2] = -sinf(fr.yaw);
            rot[8] = sinf(fr.yaw); rot[10] = cosf(fr.yaw);
            mul(model, rot, m2);
        }
        blend[kBlinkL] = blend[kBlinkR] = fr.blink_mm > 0.f ? 0.9f : 0.f;
        submit(v2, m2, blend);
    };

    // ── invariants ──
    int fails = 0;
    auto expect = [&](bool ok, const std::string& what) {
        if (!ok) { fprintf(stderr, "  FAIL: %s\n", what.c_str()); ++fails; }
    };
    auto changed = [&](const Img& a, const Img& b, int y0, int y1) {
        long n = 0;
        for (int y = y0; y < y1; ++y)
            for (int x = 0; x < W; ++x) {
                const uint8_t* p = a.px.data() + ((size_t)y * W + x) * 4;
                const uint8_t* q = b.px.data() + ((size_t)y * W + x) * 4;
                int d = 0;
                for (int c = 0; c < 3; ++c) d = std::max(d, abs((int)p[c] - (int)q[c]));
                n += d > 10;
            }
        return n;
    };
    auto same = [](const Img& a, const Img& b) { return a.px == b.px; };

    cmd("set_live_fx", {{"fx", json::array()}});
    pose(frames[0]);
    const Img plain = render();
    write_png(out + "/plain.png", plain.px.data());

    // ── Every built-in look ──
    std::vector<std::string> ids;
    const json listed = cmd("makeup_list");
    for (const json& l : listed["looks"]) if (l["builtin"] == true) ids.push_back(l["id"]);
    if (ids.empty()) fail("no built-in looks in the engine");
    std::vector<Img> neutral;
    for (const std::string& id : ids) {
        set_look(id, 1.0);
        std::vector<Img> outs;
        for (const Frame& fr : frames) {
            pose(fr);
            outs.push_back(render());
            if (face_status() != "applied") fail(id + " " + fr.tag + ": status " + face_status());
            write_png(out + "/" + id + "_" + fr.tag + ".png", outs.back().px.data());
        }
        const long face = changed(outs[0], plain, H / 4, 3 * H / 4);
        expect(face > 4000, id + ": makeup renders on the face (" + std::to_string(face) + " px)");
        expect(changed(outs[0], plain, 0, H / 10) == 0, id + ": nothing renders above the face");
        expect(changed(outs[0], plain, H - H / 10, H) == 0, id + ": nothing renders below the face");
        const long eyes = changed(outs[1], outs[0], (int)(H * 0.30), (int)(H * 0.46));
        const long mouth = changed(outs[1], outs[0], (int)(H * 0.60), (int)(H * 0.78));
        expect(eyes > 300, id + ": blink moves the eye makeup (" + std::to_string(eyes) + " px)");
        expect(mouth < 150, id + ": blink leaves the mouth alone (" + std::to_string(mouth) + " px)");
        expect(changed(outs[2], plain, H / 4, 3 * H / 4) > 4000, id + ": makeup stays on under head yaw");
        neutral.push_back(std::move(outs[0]));
    }

    // ── Live and recorded frames are the same pixels ──
    pose(frames[0]);
    for (size_t i = 0; i < ids.size(); ++i) {     // a switch is complete in the frame it happens
        set_look(ids[i], 1.0);
        expect(same(render(), neutral[i]), ids[i] + ": switching to it draws exactly what it draws alone");
        expect(same(render(), neutral[i]), ids[i] + ": drawing a frame twice gives the same pixels");
    }

    // ── The commands ──
    const std::string id = ids.front();
    set_look(id, 1.0);
    expect(!cmd("makeup_schema")["sections"].empty(), "makeup_schema");
    const json doc = cmd("makeup_get", {{"id", id}})["look"];
    cmd("makeup_patch", {{"id", id}, {"patch", {{"lips", {{"color", "#1020c0"}, {"amount", 1.0}}}}}});
    expect(changed(render(), neutral[0], H / 2, H) > 1000, "makeup_patch shows on the next frame");
    cmd("makeup_revert", {{"id", id}});
    expect(same(render(), neutral[0]), "makeup_revert restores the look");
    cmd("makeup_put", {{"id", "gate"}, {"look", doc}});
    set_look("gate", 1.0);
    expect(same(render(), neutral[0]), "makeup_put of the same document draws the same pixels");
    cmd("makeup_save", {{"id", "gate"}});
    const std::string file = g_state + "/looks/gate.json";
    expect(std::filesystem::exists(file), "a saved look is in the app's data directory");
    cmd("makeup_rename", {{"id", "gate"}, {"name", "Gate"}});
    expect(cmd("makeup_get", {{"id", "gate"}})["look"]["name"] == "Gate", "makeup_rename");
    cmd("makeup_delete", {{"id", "gate"}});
    expect(!std::filesystem::exists(file), "makeup_delete removes the file");
    render();
    expect(face_status() == "look_missing", "a deleted look reports look_missing (got " + face_status() + ")");

    // ── Cards: drawn beside the live picture without touching it ──
    set_look(ids[0], 1.0);
    const std::string card = out + "/card.jpg";
    std::filesystem::remove(card);
    cmd("makeup_card", {{"id", ids[1]}, {"size", 240}, {"path", card}});
    expect(same(render(), neutral[0]), "a card being drawn leaves the live picture alone");
    json event;
    for (int i = 0; i < 500 && event.is_null(); ++i) {
        usleep(10000);
        char* e = pms_poll_events(g_e);
        for (const json& j : json::parse(e)) if (j.value("type", "") == "makeup_card") event = j;
        pms_free(e);
    }
    int cw = 0, ch = 0, cn = 0;
    expect(event.is_object() && event.value("ok", false) && event.value("id", "") == ids[1] &&
           stbi_info(card.c_str(), &cw, &ch, &cn) && cw == 240 && ch == 240, "makeup_card writes the card: " + event.dump());
    const json where = cmd("makeup_picture");
    expect(where.size() == 4 && where["face"][0] < where["lips"][0] && where["lips"][3] < where["face"][3],
           "makeup_picture: " + where.dump());

    // ── Cost of the two things that must not hitch ──
    for (int i = 0; i < 120; ++i) { set_look(ids[(size_t)i % ids.size()], 1.0); render(); }
    print_cost("a new look every frame");
    set_look(id, 1.0);
    for (int i = 0; i < 120; ++i) {
        cmd("makeup_patch", {{"id", id}, {"patch", {{"contour", {{"up_mm", 0.02 * (i % 60)}}},
                                                    {"shadow", {{"blend_mm", 1.5 + 0.02 * (i % 60)}}}}}});
        render();
    }
    print_cost("dragging contour and shadow placement");
    cmd("makeup_revert", {{"id", id}});

    pose(frames[0]);
    cmd("face_overlay", {{"on", true}});
    const Img overlay = render();
    write_png(out + "/overlay.png", overlay.px.data());
    cmd("face_overlay", {{"on", false}});
    expect(changed(overlay, neutral[0], H / 4, 3 * H / 4) > 4000, "face_overlay renders the QA view");
    cmd("set_live_fx", {{"fx", json::array()}});
    CVPixelBufferRelease(pb);
    if (fails) { fprintf(stderr, "arkit native replay: FAIL (%d)\n", fails); return 1; }
    printf("arkit native replay (synth): PASS\n");
    return 0;
}

int main(int argc, char** argv) {
    const std::string src = argc > 1 ? argv[1] : "", out = argc > 2 ? argv[2] : "";
    if (argc < (src == "synth" ? 3 : 4)) {
        fprintf(stderr,
                "usage: %s <capture_dir> <out_dir> <look>[,<look>...] [--amount X] [--every N] [--frames a,b]\n"
                "       %*s [--raw] [--overlay] [--lids] [--time] [--faces FILE]\n"
                "       %s synth <out_dir>\n", argv[0], (int)strlen(argv[0]), "", argv[0]);
        return 2;
    }
    Options opt;
    for (int i = src == "synth" ? 3 : 4; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) fail(a + " needs a value");
            return argv[++i];
        };
        if (a == "--every") opt.every = atoi(value().c_str());
        else if (a == "--amount") opt.amount = atof(value().c_str());
        else if (a == "--raw") opt.raw = true;
        else if (a == "--lids") opt.lids = true;
        else if (a == "--time") opt.time = true;
        else if (a == "--faces") opt.faces = value();
        else if (a == "--overlay") g_face_overlay = true;
        else if (a == "--frames") {
            const std::string list = value();
            for (size_t p = 0; p < list.size();) {
                const size_t q = std::min(list.find(',', p), list.size());
                opt.only.insert(atoi(list.substr(p, q - p).c_str()));
                p = q + 1;
            }
        } else fail("unknown option " + a);
    }
    std::error_code ec;
    std::filesystem::create_directories(out, ec);
    stbi_write_png_compression_level = 2;
    @autoreleasepool {
        const char* sd = getenv("PMS_SHADER_DIR");
        const std::string home = getenv("HOME") ? getenv("HOME") : "";
        metal_render_set_shader_dir(sd ? sd : (home + "/dev/pms-ios/Shaders/msl").c_str());
        g_dev = MTLCreateSystemDefaultDevice();
        if (!g_dev) fail("no Metal device");
        const char* ar = getenv("PMS_ASSET_ROOT");
        const std::string assets = ar ? ar : home + "/dev/pms-ios/Engine/EngineAssets";
        g_e = pms_create((__bridge void*)g_dev, assets.c_str(), g_state.c_str());
        if (!g_e) fail("pms_create");
        g_rq = [g_dev newCommandQueue];
        const int rc = src == "synth" ? run_synth(out) : run_fixture(src, out, argv[3], opt);
        pms_destroy(g_e);
        fflush(stdout);
        _Exit(rc);      // ONNX Runtime's own statics abort in the wrong order on a normal exit
    }
}

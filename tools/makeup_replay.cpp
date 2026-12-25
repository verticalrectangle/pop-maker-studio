// makeup-replay — draws makeup looks onto a recorded face capture with the
// desktop renderer, offscreen on the real GPU. Usage: docs/ARKIT_REPLAY_QA.md.
#include "change_skin.h"
#include "color_steady.h"
#include "egl_offscreen.h"
#include "makeup/capture.h"
#include "makeup/makeup.h"
#include "paths.h"
#include "stb_image_write.h"
#include "generated/arkit_canonical.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <set>
#include <string>
#include <vector>

extern int stbi_write_png_compression_level;

namespace {

namespace fs = std::filesystem;
using makeup::json;
using Clock = std::chrono::steady_clock;

const char* kUsage =
    "usage: makeup-replay <capture dir> <out dir> <look>[,<look>...] [options]\n"
    "  <look>            a look id, or a look JSON file\n"
    "  --amount X        0..2, 1 = as designed\n"
    "  --every N         every Nth frame plus the hardest ones (default 15)\n"
    "  --frames a,b      exactly these frames, by number in fNNNN.jpg\n"
    "  --raw             also write the untouched frame\n"
    "  --split X         bare face left of X (0..1)\n"
    "  --solo SECTION    only this section of the look\n"
    "  --overlay         mesh, lash lines and lip contour instead of makeup\n"
    "  --crop PART       eyes, lips, cheeks, jaw, forehead or face, at --zoom\n"
    "  --zoom X          enlarge crops (default 2)\n"
    "  --sheet           one image: a row per frame, bare face then each look\n"
    "  --mp4             the whole capture as video, bare face beside the look\n"
    "  --skin X          darken (-1) or lighten (1) the wearer's skin, to test looks\n"
    "  --faces FILE      save the measured faces, for arkit-native-replay --faces\n"
    "  --steady          every frame: does the makeup change color when the skin does not;\n"
    "                    each look and its base alone, no images, fails when it does\n"
    "  --verbose         --steady names every fault\n"
    "  --time            print CPU and GPU time per frame\n";

[[noreturn]] void fail(const std::string& m) {
    fprintf(stderr, "makeup-replay: %s\n", m.c_str());
    exit(1);
}

struct Image {
    int w = 0, h = 0;
    std::vector<uint8_t> px;                // RGBA
    Image() = default;
    Image(int w_, int h_) : w(w_), h(h_), px((size_t)w_ * (size_t)h_ * 4, 255) {}
};

struct Box { float x0, y0, x1, y1; };

// Screen bounds of a part of the face, found on the canonical head.
Box part_box(const ARKitFace3D& f, const std::string& part) {
    struct Part { const char* name; float x, y0, y1; };
    static const Part kParts[] = {{"eyes", 60.f, 8.f, 48.f}, {"lips", 30.f, -58.f, -24.f},
                                  {"cheeks", 75.f, -34.f, 26.f}, {"jaw", 75.f, -90.f, -22.f},
                                  {"forehead", 75.f, 34.f, 95.f}, {"face", 75.f, -90.f, 95.f}};
    const auto p = std::find_if(std::begin(kParts), std::end(kParts), [&](const Part& q) { return part == q.name; });
    if (p == std::end(kParts)) fail("unknown part " + part);
    float mv[16], m[16];
    auto mul = [](const float* a, const float* b, float* o) {
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) {
                o[c * 4 + r] = 0.f;
                for (int k = 0; k < 4; ++k) o[c * 4 + r] += a[k * 4 + r] * b[c * 4 + k];
            }
    };
    mul(f.view, f.model, mv);
    mul(f.proj, mv, m);
    Box b{1e9f, 1e9f, -1e9f, -1e9f};
    for (int i = 0; i < ARKIT_NPTS; ++i) {
        const float* c = k_arkit_canonical[i];
        if (std::fabs(c[0]) > p->x || c[1] < p->y0 || c[1] > p->y1) continue;
        const float* v = f.verts[i];
        const float cw = m[3] * v[0] + m[7] * v[1] + m[11] * v[2] + m[15];
        const float x = ((m[0] * v[0] + m[4] * v[1] + m[8] * v[2] + m[12]) / cw * 0.5f + 0.5f) * (float)f.w;
        const float y = (0.5f - (m[1] * v[0] + m[5] * v[1] + m[9] * v[2] + m[13]) / cw * 0.5f) * (float)f.h;
        b.x0 = std::min(b.x0, x); b.x1 = std::max(b.x1, x);
        b.y0 = std::min(b.y0, y); b.y1 = std::max(b.y1, y);
    }
    const float pad = 0.05f * (b.x1 - b.x0);
    return {std::max(b.x0 - pad, 0.f), std::max(b.y0 - pad, 0.f),
            std::min(b.x1 + pad, (float)f.w), std::min(b.y1 + pad, (float)f.h)};
}

Image crop(const Image& src, const Box& b, float zoom) {
    Image out(std::max((int)((b.x1 - b.x0) * zoom), 1), std::max((int)((b.y1 - b.y0) * zoom), 1));
    for (int y = 0; y < out.h; ++y)
        for (int x = 0; x < out.w; ++x) {
            const float fx = std::clamp(b.x0 + ((float)x + 0.5f) / zoom - 0.5f, 0.f, (float)src.w - 1.001f);
            const float fy = std::clamp(b.y0 + ((float)y + 0.5f) / zoom - 0.5f, 0.f, (float)src.h - 1.001f);
            const int ix = (int)fx, iy = (int)fy;
            const float ax = fx - (float)ix, ay = fy - (float)iy;
            const uint8_t* p = &src.px[((size_t)iy * (size_t)src.w + (size_t)ix) * 4];
            const uint8_t* q = p + (size_t)src.w * 4;
            uint8_t* o = &out.px[((size_t)y * (size_t)out.w + (size_t)x) * 4];
            for (int c = 0; c < 3; ++c)
                o[c] = (uint8_t)((p[c] * (1 - ax) + p[c + 4] * ax) * (1 - ay) + (q[c] * (1 - ax) + q[c + 4] * ax) * ay + 0.5f);
        }
    return out;
}

void paste(Image& dst, const Image& src, int x0, int y0) {
    for (int y = 0; y < src.h && y0 + y < dst.h; ++y)
        std::memcpy(&dst.px[((size_t)(y0 + y) * (size_t)dst.w + (size_t)x0) * 4], &src.px[(size_t)y * (size_t)src.w * 4],
                    (size_t)std::min(src.w, dst.w - x0) * 4);
}

// PNG encoding is the slow part; it runs beside the rendering.
class Writer {
public:
    void png(std::string path, Image im) {
        if (jobs_.size() >= 8) { jobs_.front().get(); jobs_.erase(jobs_.begin()); }
        jobs_.push_back(std::async(std::launch::async, [path = std::move(path), im = std::move(im)] {
            if (!stbi_write_png(path.c_str(), im.w, im.h, 4, im.px.data(), im.w * 4)) fail("cannot write " + path);
        }));
        ++count;
    }
    void finish() { for (auto& j : jobs_) j.get(); jobs_.clear(); }
    int count = 0;
private:
    std::vector<std::future<void>> jobs_;
};

std::set<int> parse_list(const std::string& s) {
    std::set<int> out;
    for (size_t p = 0; p < s.size();) {
        const size_t q = std::min(s.find(',', p), s.size());
        out.insert(atoi(s.substr(p, q - p).c_str()));
        p = q + 1;
    }
    return out;
}

double median(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) { fputs(kUsage, stderr); return 2; }
    const std::string dir = argv[1], out = argv[2], look_arg = argv[3];
    int every = 15;
    std::set<int> only;
    bool raw = false, sheet = false, mp4 = false, timing = false, steady = false, verbose = false;
    std::string part, faces;
    float zoom = 2.f, skin = 0.f;
    makeup::RenderOptions opt;
    for (int i = 4; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) fail(a + " needs a value");
            return argv[++i];
        };
        if (a == "--every") every = std::max(atoi(value().c_str()), 1);
        else if (a == "--frames") only = parse_list(value());
        else if (a == "--amount") opt.amount = (float)atof(value().c_str());
        else if (a == "--split") opt.split = (float)atof(value().c_str());
        else if (a == "--solo") opt.solo = value();
        else if (a == "--overlay") opt.overlay = true;
        else if (a == "--raw") raw = true;
        else if (a == "--sheet") sheet = true;
        else if (a == "--mp4") mp4 = true;
        else if (a == "--time") timing = true;
        else if (a == "--steady") steady = true;
        else if (a == "--verbose") verbose = true;
        else if (a == "--faces") faces = value();
        else if (a == "--crop") part = value();
        else if (a == "--zoom") zoom = (float)atof(value().c_str());
        else if (a == "--skin") skin = (float)atof(value().c_str());
        else { fputs(kUsage, stderr); fail("unknown option " + a); }
    }
    if (!opt.solo.empty() && std::none_of(makeup::schema().begin(), makeup::schema().end(),
                                          [&](const auto& s) { return opt.solo == s.id; }))
        fail("no section " + opt.solo);

    const char* assets = getenv("PMS_ASSET_ROOT");
    pms_set_asset_root(assets ? assets : PMS_SOURCE_DIR);
    std::vector<std::pair<std::string, std::string>> looks;   // id, name for files
    for (size_t p = 0; p < look_arg.size();) {
        const size_t q = std::min(look_arg.find(',', p), look_arg.size());
        const std::string arg = look_arg.substr(p, q - p);
        p = q + 1;
        if (fs::path(arg).extension() != ".json") { looks.emplace_back(arg, arg); continue; }
        std::ifstream in(arg);
        const json doc = json::parse(in, nullptr, false);
        std::string err;
        const std::string id = "replay-" + std::to_string(looks.size());
        if (doc.is_discarded()) fail(arg + ": not valid JSON");
        if (!makeup::put(id, doc, &err)) fail(arg + ": " + err);
        looks.emplace_back(id, fs::path(arg).stem().string());
    }

    std::string err;
    const auto cap = makeup::Capture::open(dir, &err);
    if (!cap) fail(err);
    const int n = (int)cap->frames().size();
    std::error_code ec;
    fs::create_directories(out, ec);
    stbi_write_png_compression_level = 4;

    // Which frames to write: a stride, each guided step, and the hardest poses.
    std::set<int> pick;
    if (!only.empty()) {
        for (int i = 0; i < n; ++i) if (only.erase(cap->frames()[(size_t)i].number)) pick.insert(i);
        if (!only.empty()) fail("no frame f" + std::to_string(*only.begin()));
    } else if (!steady) {
        for (int i = 0; i < n; i += every) pick.insert(i);
        for (const auto& c : cap->conditions()) pick.insert((c.first + c.last) / 2);
        // Blendshapes in MediaPipe order: blinks 9 and 10, jaw 25, smiles 44 and 45.
        float best[4] = {-1.f, -1.f, -1.f, -1.f};
        int at[4] = {0, 0, 0, 0};
        for (int i = 0; i < n; ++i) {
            json rec;
            std::vector<float> verts;
            std::vector<uint8_t> jpeg;
            if (!cap->read_raw(i, rec, verts, jpeg, nullptr) || rec.value("blend", json::array()).size() < 52) continue;
            const json &b = rec["blend"], &m = rec["model"];
            const float v[4] = {b[9].get<float>() + b[10].get<float>(), b[25].get<float>(),
                                b[44].get<float>() + b[45].get<float>(), std::fabs(m[8].get<float>())};
            for (int k = 0; k < 4; ++k) if (v[k] > best[k]) { best[k] = v[k]; at[k] = i; }
        }
        for (int i : at) pick.insert(i);
    }

    if (!egl_offscreen()) fail("no OpenGL context");
    if (timing) printf("GPU: %s\n", (const char*)glGetString(GL_RENDERER));
    GLuint tex[2], fbo, query;
    glGenTextures(2, tex);
    glGenFramebuffers(1, &fbo);
    glGenQueries(1, &query);
    int tw = 0, th = 0;
    Writer writer;
    FILE* video = nullptr;
    Image canvas;
    std::vector<std::vector<Image>> rows;
    std::vector<double> cpu_ms, gpu_ms;

    // Filters run in time, so a picked frame is reached through the ones before it.
    constexpr int kLead = 10;
    std::set<int> visit;
    for (int i = 0; i < n; ++i) if (mp4 || steady) visit.insert(i);
    for (int i : pick) for (int k = std::max(i - kLead, 0); k <= i; ++k) visit.insert(k);

    std::ofstream face_file;
    if (!faces.empty()) face_file.open(faces, std::ios::binary);
    const ColorSteady color;
    std::vector<ColorSteady::Series> series;
    if (steady)
        for (const auto& look : looks)
            for (const char* part : {" base", ""}) { series.emplace_back(); series.back().name = look.second + part; }
    const auto t0 = Clock::now();
    for (int i : visit) {
        const auto fr = cap->frame_wait(i);
        const int number = cap->frames()[(size_t)i].number;
        if (!fr) fail("cannot read frame f" + std::to_string(number));
        const int w = fr->w, h = fr->h;
        if (!faces.empty() && !(face_file.write((const char*)&number, sizeof(number)) &&
                                face_file.write((const char*)&fr->face, sizeof(fr->face))))
            fail("cannot write " + faces);
        if (w != tw || h != th) {
            for (GLuint t : tex) {
                glBindTexture(GL_TEXTURE_2D, t);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            }
            tw = w; th = h;
        }
        Image bare(w, h);
        std::memcpy(bare.px.data(), fr->rgba.get(), bare.px.size());
        if (skin != 0.f) change_skin(bare.px.data(), bare.px.size(), skin, 1.f);
        glBindTexture(GL_TEXTURE_2D, tex[0]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, bare.px.data());

        auto read_back = [&] {
            Image im(w, h);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[1], 0);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, im.px.data());
            return im;
        };
        if (steady) {
            opt.time_s = fr->t;
            if (!fr->face.valid) continue;
            const ColorSteady::Areas areas = color.find(fr->face);
            const ColorSteady::Sample was = color.read(areas, bare.px.data());
            for (size_t k = 0; k < series.size(); ++k) {
                makeup::RenderOptions one = opt;
                if (k % 2 == 0) one.solo = "base";
                const char* status = "";
                if (!makeup::gl_render(tex[0], tex[1], w, h, fr->face, looks[k / 2].first, one, &status))
                    fail("f" + std::to_string(number) + ": " + status);
                color.add(series[k], number, fr->t, areas, was, color.read(areas, read_back().px.data()), verbose);
            }
            continue;
        }

        const bool picked = pick.count(i) != 0;
        char name[32];
        snprintf(name, sizeof(name), "f%04d", number);
        Box box{0.f, 0.f, (float)w, (float)h};
        if (!part.empty() && fr->face.valid) box = part_box(fr->face, part);
        auto cut = [&](const Image& im) { return part.empty() ? im : crop(im, box, zoom); };
        std::vector<Image> row;
        if (picked && sheet) row.push_back(cut(bare));
        if (picked && raw) writer.png(out + "/" + name + "_raw.png", cut(bare));
        opt.time_s = fr->t;
        for (size_t k = 0; k < looks.size(); ++k) {
            const char* status = "";
            const auto a = Clock::now();
            glBeginQuery(GL_TIME_ELAPSED, query);
            const bool drawn = makeup::gl_render(tex[0], tex[1], w, h, fr->face, looks[k].first, opt, &status);
            glEndQuery(GL_TIME_ELAPSED);
            cpu_ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - a).count());
            if (!drawn && (std::strcmp(status, "no_face") != 0 || picked))
                fail(std::string(name) + ": " + status + " (" + looks[k].second + ")");
            GLuint64 ns = 0;
            glGetQueryObjectui64v(query, GL_QUERY_RESULT, &ns);
            gpu_ms.push_back((double)ns * 1e-6);
            if (!picked && !(mp4 && k == 0)) continue;
            const Image made = drawn ? read_back() : bare;
            if (mp4 && k == 0) {
                const Image l = cut(bare), r = cut(made);
                if (!video) {
                    canvas = Image((2 * l.w) & ~1, l.h & ~1);
                    char cmd[1024];
                    snprintf(cmd, sizeof(cmd), "ffmpeg -v error -y -f rawvideo -pix_fmt rgba -s %dx%d -r %.3f -i - "
                             "-c:v libx264 -crf 18 -preset veryfast -pix_fmt yuv420p '%s/%s.mp4'",
                             canvas.w, canvas.h, (double)n / std::max(cap->seconds(), 0.1), out.c_str(), looks[0].second.c_str());
                    video = popen(cmd, "w");
                    if (!video) fail("cannot run ffmpeg");
                }
                paste(canvas, l, 0, 0);
                paste(canvas, r, canvas.w / 2, 0);
                if (fwrite(canvas.px.data(), 1, canvas.px.size(), video) != canvas.px.size()) fail("ffmpeg stopped");
            }
            if (!picked) continue;
            if (sheet) row.push_back(cut(made));
            else writer.png(out + "/" + name + (looks.size() > 1 ? "_" + looks[k].second : "") + ".png", cut(made));
        }
        if (picked && sheet) rows.push_back(std::move(row));
    }
    if (video && pclose(video) != 0) fail("ffmpeg failed");
    if (!rows.empty()) {
        int w = 0, h = 0;
        for (const auto& r : rows) {
            int rw = 0;
            for (const Image& im : r) rw += im.w + 4;
            w = std::max(w, rw);
            h += r[0].h + 4;
        }
        Image all(w, h);
        int y = 0;
        for (const auto& r : rows) {
            int x = 0;
            for (const Image& im : r) { paste(all, im, x, y); x += im.w + 4; }
            y += r[0].h + 4;
        }
        writer.png(out + "/sheet" + (part.empty() ? "" : "_" + part) + ".png", std::move(all));
    }
    writer.finish();
    printf("makeup-replay: %zu frames drawn, %d images in %s (%.1f s)\n", visit.size(), writer.count, out.c_str(),
           std::chrono::duration<double>(Clock::now() - t0).count());
    if (timing) {
        std::vector<double> warm_c(cpu_ms.begin() + std::min<long>(5, (long)cpu_ms.size()), cpu_ms.end());
        std::vector<double> warm_g(gpu_ms.begin() + std::min<long>(5, (long)gpu_ms.size()), gpu_ms.end());
        printf("per frame at %dx%d, median: GPU %.2f ms, CPU %.2f ms\n", tw, th, median(warm_g), median(warm_c));
    }
    const bool good = !steady || ColorSteady::report(series);
    makeup::gl_shutdown();
    return good ? 0 : 1;
}

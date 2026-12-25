// capture.cpp — recorded face captures (see capture.h).
#include "capture.h"
#include "arkit_eyes.h"
#include "globals.h"
#include <turbojpeg.h>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>

namespace fs = std::filesystem;

namespace makeup {
namespace {

bool set_err(std::string* err, std::string msg) {
    if (err) *err = std::move(msg);
    return false;
}

struct TjHandle {
    tjhandle h = tjInitDecompress();
    ~TjHandle() { if (h) tjDestroy(h); }
};
tjhandle tj() {
    static thread_local TjHandle t;
    return t.h;
}

bool number(const json& rec, const char* key, double& out) {
    const auto it = rec.find(key);
    if (it == rec.end() || !it->is_number()) return false;
    out = it->get<double>();
    return std::isfinite(out);
}

// Exactly n numbers, each within ±1e6 (sensor values and matrices are far
// smaller), so later arithmetic cannot overflow.
bool floats(const json& rec, const char* key, float* out, size_t n) {
    const auto it = rec.find(key);
    if (it == rec.end() || !it->is_array() || it->size() != n) return false;
    for (size_t i = 0; i < n; ++i) {
        const json& v = (*it)[i];
        if (!v.is_number()) return false;
        const double d = v.get<double>();
        if (!(std::fabs(d) <= 1e6)) return false;
        out[i] = (float)d;
    }
    return true;
}

// A tracked face is in front of the camera and near the picture.
bool projects_near_frame(const ARKitFace3D& f) {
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
    for (const auto& p : f.verts) {
        const float cw = m[3] * p[0] + m[7] * p[1] + m[11] * p[2] + m[15];
        if (!(cw > 1e-3f)) return false;
        const float x = (m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12]) / cw;
        const float y = (m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13]) / cw;
        if (!(std::fabs(x) < 8.f && std::fabs(y) < 8.f)) return false;
    }
    return true;
}

// ── frames.jsonl lines ───────────────────────────────────────────────────────
// Finds a line's top-level values without parsing them: 90 % of a line is the
// mesh, and the index never needs it.
struct Span { const char* b = nullptr; const char* e = nullptr; };

const char* skip_ws(const char* p, const char* e) {
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\r')) ++p;
    return p;
}
const char* skip_string(const char* p, const char* e) {   // p at the opening quote
    for (++p; p < e; ++p) {
        if (*p == '\\') ++p;
        else if (*p == '"') return p + 1;
    }
    return nullptr;
}
const char* skip_value(const char* p, const char* e) {
    if (p >= e) return nullptr;
    if (*p == '"') return skip_string(p, e);
    if (*p != '[' && *p != '{') {
        while (p < e && *p != ',' && *p != '}' && *p != ']') ++p;
        return p;
    }
    if (*p == '[') {   // the usual flat list of numbers, at memchr speed
        const char* b = p + 1;
        const char* close = (const char*)std::memchr(b, ']', (size_t)(e - b));
        if (!close) return nullptr;
        const size_t n = (size_t)(close - b);
        if (!std::memchr(b, '[', n) && !std::memchr(b, '{', n) && !std::memchr(b, '"', n)) return close + 1;
    }
    int depth = 0;
    while (p < e) {
        const char c = *p;
        if (c == '"') {
            if (!(p = skip_string(p, e))) return nullptr;
            continue;
        }
        ++p;
        if (c == '[' || c == '{') ++depth;
        else if ((c == ']' || c == '}') && --depth == 0) return p;
    }
    return nullptr;
}

template <class Fn>   // fn(key, value span); false when the line is not a complete object
bool each_member(const char* p, const char* e, Fn&& fn) {
    p = skip_ws(p, e);
    if (p >= e || *p != '{') return false;
    p = skip_ws(p + 1, e);
    while (p < e && *p == '"') {
        const char* ke = skip_string(p, e);
        if (!ke) return false;
        const std::string_view key(p + 1, (size_t)(ke - p - 2));
        p = skip_ws(ke, e);
        if (p >= e || *p != ':') return false;
        p = skip_ws(p + 1, e);
        const char* ve = skip_value(p, e);
        if (!ve) return false;
        fn(key, Span{p, ve});
        p = skip_ws(ve, e);
        if (p < e && *p == ',') { p = skip_ws(p + 1, e); continue; }
        return p < e && *p == '}';
    }
    return false;
}

struct LineHead {
    double      t = 0.0;
    std::string img, cond;
    bool        settled = false, mesh = false;
};

bool read_head(const char* b, const char* e, LineHead& out) {
    bool have_t = false;
    auto text = [](Span s) {
        const json j = json::parse(s.b, s.e, nullptr, false);
        return j.is_string() ? j.get<std::string>() : std::string();
    };
    const bool whole = each_member(b, e, [&](std::string_view k, Span v) {
        if (k == "t") {
            const json j = json::parse(v.b, v.e, nullptr, false);
            have_t = j.is_number();
            if (have_t) out.t = j.get<double>();
        } else if (k == "img") out.img = text(v);
        else if (k == "cond") out.cond = text(v);
        else if (k == "settled") out.settled = v.b < v.e && *v.b == 't';
        else if (k == "verts") out.mesh = true;
    });
    return whole && have_t;
}

bool read_at(int fd, char* dst, size_t n, off_t at) {
    while (n > 0) {
        const ssize_t r = pread(fd, dst, n, at);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        dst += r; n -= (size_t)r; at += r;
    }
    return true;
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < (64 << 20);
    if (ok) {
        out.resize((size_t)st.st_size);
        ok = read_at(fd, (char*)out.data(), out.size(), 0);
    }
    ::close(fd);
    return ok;
}

bool is_image_name(const std::string& n) {
    return n.size() > 4 && n.compare(n.size() - 4, 4, ".jpg") == 0 && n.find('/') == std::string::npos;
}

std::vector<std::string> image_names(const std::string& dir) {
    std::vector<std::string> v;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::string n = it->path().filename().string();
        if (is_image_name(n)) v.push_back(std::move(n));
    }
    return v;
}

// First and last recorded time, from the ends of the file only.
double quick_seconds(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0.0;
    struct stat st{};
    double t0 = 0.0, t1 = 0.0;
    if (fstat(fd, &st) == 0 && st.st_size > 0) {
        const size_t n = (size_t)std::min<off_t>(st.st_size, 512 << 10);   // a line is ~80 KB
        std::string buf(n, '\0');
        LineHead h;
        if (read_at(fd, buf.data(), n, 0)) {
            const size_t nl = buf.find('\n');
            if (nl != std::string::npos && read_head(buf.data(), buf.data() + nl, h)) t0 = t1 = h.t;
        }
        if (read_at(fd, buf.data(), n, st.st_size - (off_t)n)) {
            size_t end = buf.rfind('\n');
            const size_t nl = end == std::string::npos || end == 0 ? std::string::npos : buf.rfind('\n', end - 1);
            const size_t b = nl == std::string::npos ? 0 : nl + 1;
            if (end != std::string::npos && read_head(buf.data() + b, buf.data() + end, h)) t1 = h.t;
        }
    }
    ::close(fd);
    return std::max(0.0, t1 - t0);
}

}  // namespace

// ── Building blocks ──────────────────────────────────────────────────────────

bool face_from_record(const json& rec, const float* verts, ARKitFace3D& out, std::string* err) {
    out = ARKitFace3D{};
    double t = 0.0, w = 0.0, h = 0.0;
    if (!rec.is_object()) return set_err(err, "not an object");
    if (!number(rec, "t", t)) return set_err(err, "t");
    if (!number(rec, "w", w) || !(w >= 16 && w <= kMaxFrameSide)) return set_err(err, "w");
    if (!number(rec, "h", h) || !(h >= 16 && h <= kMaxFrameSide)) return set_err(err, "h");
    out.t = t;
    out.w = (int)w;
    out.h = (int)h;
    if (!verts) return true;

    for (int i = 0; i < kFaceFloats; ++i)   // anchor space: a head is within a meter
        if (!(std::fabs(verts[i]) < 1.f)) return set_err(err, "verts");
    std::memcpy(out.verts, verts, sizeof(out.verts));
    if (!floats(rec, "model", out.model, 16)) return set_err(err, "model");
    if (!floats(rec, "view", out.view, 16)) return set_err(err, "view");
    if (!floats(rec, "proj", out.proj, 16)) return set_err(err, "proj");
    if (rec.contains("blend")) {
        if (!floats(rec, "blend", out.blend, ARKIT_NBLEND)) return set_err(err, "blend");
        out.has_blend = true;
    }
    if (rec.contains("eye_l") && rec.contains("eye_r")) {   // eye 0 = the person's right eye
        if (!floats(rec, "eye_r", out.eyes.xform[0], 16)) return set_err(err, "eye_r");
        if (!floats(rec, "eye_l", out.eyes.xform[1], 16)) return set_err(err, "eye_l");
        out.eyes.have_xform = true;
    }
    if (const auto it = rec.find("light"); it != rec.end()) {
        if (!it->is_object()) return set_err(err, "light");
        double v = 0.0;
        if (number(*it, "ambient", v) && v > 0.0) out.light.ambient = (float)std::min(v, 1e6);
        if (number(*it, "kelvin", v) && v > 0.0) out.light.kelvin = (float)std::min(v, 1e6);
        if (it->contains("dir") && it->contains("sh")) {
            if (!floats(*it, "dir", out.light.dir, 3)) return set_err(err, "light.dir");
            if (!floats(*it, "sh", out.light.sh, 27)) return set_err(err, "light.sh");
            if (number(*it, "intensity", v)) out.light.intensity = (float)std::clamp(v, 0.0, 1e6);
            out.light.directional = true;
        }
    }
    out.valid = projects_near_frame(out);
    return true;
}

bool jpeg_size(const uint8_t* jpeg, size_t len, int& w, int& h) {
    int sub = 0, cs = 0;
    return tj() && len > 0 &&
           tjDecompressHeader3(tj(), jpeg, (unsigned long)len, &w, &h, &sub, &cs) == 0 &&
           w > 0 && h > 0 && w <= kMaxFrameSide && h <= kMaxFrameSide;
}

bool decode_frame(const uint8_t* jpeg, size_t len, StudioFrame& f, std::string* err) {
    int w = 0, h = 0;
    if (!jpeg_size(jpeg, len, w, h)) return set_err(err, "The picture is damaged.");
    if (w != f.w || h != f.h) return set_err(err, "The picture has the wrong size.");
    f.rgba.reset(new uint8_t[(size_t)w * (size_t)h * 4]);   // filled by the decoder
    // LIMITSCANS: a crafted progressive file could otherwise decode for minutes.
    if (tjDecompress2(tj(), jpeg, (unsigned long)len, f.rgba.get(), w, w * 4, h, TJPF_RGBA,
                      TJFLAG_ACCURATEDCT | TJFLAG_LIMITSCANS) != 0 &&
        tjGetErrorCode(tj()) != TJERR_WARNING)
        return set_err(err, "The picture is damaged.");
    if (!f.face.valid) return true;
    ArkitPixels px;
    px.data = f.rgba.get();
    px.w = w; px.h = h; px.stride = w * 4; px.bpp = 4;
    px.rgba = true;
    static std::mutex eyes;   // the measurement keeps one stream's filter state
    std::lock_guard<std::mutex> lk(eyes);
    static const bool always = (arkit_eyes_set_mode(ArkitEyesMode::Always), true);
    (void)always;             // faces are corrected ahead of the renderer that would ask for it
    arkit_eyes_update(&f.face, px);
    return true;
}

// ── Finding captures ─────────────────────────────────────────────────────────

std::vector<std::string> capture_roots() {
    std::vector<std::string> v;
    if (const char* env = getenv("PMS_CAPTURE_DIR"); env && *env) v.push_back(env);
    const char* home = getenv("HOME");
    const std::string data = !g_managed_dir.empty() ? g_managed_dir
                             : std::string(home ? home : "/tmp") + "/.local/share/pop-maker-studio";
    v.push_back(data + "/captures");
    return v;
}

std::vector<CaptureInfo> list_captures() {
    std::vector<CaptureInfo> out;
    std::unordered_set<std::string> seen;
    for (const std::string& root : capture_roots()) {
        std::error_code ec;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string dir = it->path().string(), lines = dir + "/frames.jsonl";
            struct stat st{};
            if (stat(lines.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            std::error_code ec2;
            if (!seen.insert(fs::weakly_canonical(it->path(), ec2).string()).second) continue;
            CaptureInfo c;
            c.path = dir;
            c.frames = (int)image_names(dir).size();
            if (c.frames == 0) continue;
            c.seconds = quick_seconds(lines);
            const std::string name = it->path().filename().string();
            const size_t us = name.rfind('_');
            if (us != std::string::npos)
                std::from_chars(name.data() + us + 1, name.data() + name.size(), c.recorded);
            if (c.recorded <= 0) c.recorded = (int64_t)st.st_mtime;
            out.push_back(std::move(c));
        }
    }
    std::sort(out.begin(), out.end(), [](const CaptureInfo& a, const CaptureInfo& b) {
        return a.recorded != b.recorded ? a.recorded > b.recorded : a.path < b.path;
    });
    return out;
}

bool capture_thumbnail(const std::string& dir, int min_width,
                       std::vector<uint8_t>& rgba, int& w, int& h) {
    std::vector<std::string> names = image_names(dir);
    if (names.empty()) return false;
    std::sort(names.begin(), names.end());
    // Past the first step's lead-in: a guided capture opens looking at the lens.
    const std::string& pick = names[std::min(names.size() / 2, (size_t)45)];
    std::vector<uint8_t> jpeg;
    int fw = 0, fh = 0;
    if (!read_file(dir + "/" + pick, jpeg) || !jpeg_size(jpeg.data(), jpeg.size(), fw, fh)) return false;
    w = fw; h = fh;
    int n = 0;
    const tjscalingfactor* s = tjGetScalingFactors(&n);
    for (int i = 0; s && i < n; ++i) {
        const int sw = TJSCALED(fw, s[i]), sh = TJSCALED(fh, s[i]);
        if (sw >= min_width && sw < w) { w = sw; h = sh; }
    }
    rgba.resize((size_t)w * (size_t)h * 4);
    return tjDecompress2(tj(), jpeg.data(), (unsigned long)jpeg.size(), rgba.data(), w, w * 4, h,
                         TJPF_RGBA, TJFLAG_FASTDCT | TJFLAG_LIMITSCANS) == 0 ||
           tjGetErrorCode(tj()) == TJERR_WARNING;
}

// ── Playback ─────────────────────────────────────────────────────────────────

struct Capture::Impl {
    // Eight frames ahead ride out a 250 ms hiccup; the frame behind the
    // playhead stays for a paused step back. About 60 MB at 1080×1440.
    static constexpr int kAhead = 8, kBehind = 1;

    struct Line { off_t at = 0; size_t len = 0; std::string img; };
    std::string dir;
    int fd = -1;
    std::vector<Line> lines;
    std::vector<Frame> frames;
    std::vector<Condition> conds;

    std::mutex mu;
    std::condition_variable wake, done;
    std::map<int, FramePtr> ready;
    std::vector<char> bad;
    int  want = -1;                // nothing is decoded before the first request
    bool stop = false;
    std::thread worker;

    ~Impl() {
        { std::lock_guard<std::mutex> lk(mu); stop = true; }
        wake.notify_all();
        if (worker.joinable()) worker.join();
        if (fd >= 0) ::close(fd);
    }

    int ahead_of_want(int i) const {   // 0 = the playhead, counting forward around the loop
        const int n = (int)frames.size();
        return (i - want + n) % n;
    }
    bool wanted(int i) const {
        const int d = ahead_of_want(i);
        return d <= kAhead || d >= (int)frames.size() - kBehind;
    }
    int next_missing() const {
        if (want < 0) return -1;
        const int n = (int)frames.size();
        for (int k = 0; k <= std::min(kAhead, n - 1); ++k) {
            const int i = (want + k) % n;
            if (!bad[(size_t)i] && !ready.count(i)) return i;
        }
        return -1;
    }

    bool read_raw(int i, json& rec, std::vector<float>& verts,
                  std::vector<uint8_t>& jpeg, std::string* err) const {
        if (i < 0 || i >= (int)lines.size()) return set_err(err, "no such frame");
        const Line& l = lines[(size_t)i];
        std::string text(l.len, '\0');
        if (!read_at(fd, text.data(), l.len, l.at)) return set_err(err, "frames.jsonl");
        rec = json::parse(text, nullptr, false);
        if (!rec.is_object()) return set_err(err, "frames.jsonl");
        verts.resize((size_t)kFaceFloats);
        if (!floats(rec, "verts", verts.data(), verts.size())) return set_err(err, "verts");
        rec.erase("verts");
        rec.erase("img");
        return read_file(dir + "/" + l.img, jpeg) || set_err(err, l.img);
    }

    void run() {
        json rec;
        std::vector<float> verts;
        std::vector<uint8_t> jpeg;
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            int i = -1;
            wake.wait(lk, [&] { return stop || (i = next_missing()) >= 0; });
            if (stop) return;
            for (auto it = ready.begin(); it != ready.end();)
                it = wanted(it->first) ? std::next(it) : ready.erase(it);
            lk.unlock();
            auto f = std::make_shared<StudioFrame>();
            f->index = i;
            bool ok = read_raw(i, rec, verts, jpeg, nullptr) &&
                      face_from_record(rec, verts.data(), f->face, nullptr);
            if (ok) {
                f->t = f->face.t;
                f->w = f->face.w;
                f->h = f->face.h;
                ok = decode_frame(jpeg.data(), jpeg.size(), *f, nullptr);
            }
            lk.lock();
            if (!ok) bad[(size_t)i] = 1;
            else if (wanted(i)) ready[i] = std::move(f);
            done.notify_all();
        }
    }
};

Capture::Capture(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
    impl_->worker = std::thread([m = impl_.get()] { m->run(); });
}
Capture::~Capture() = default;

std::unique_ptr<Capture> Capture::open(const std::string& dir, std::string* err) {
    auto m = std::make_unique<Impl>();
    m->dir = dir;
    m->fd = ::open((dir + "/frames.jsonl").c_str(), O_RDONLY | O_CLOEXEC);
    if (m->fd < 0) { set_err(err, "This recording can't be opened."); return nullptr; }
    std::unordered_set<std::string> images;
    for (auto& n : image_names(dir)) images.insert(std::move(n));

    std::string buf;
    size_t have = 0;               // unconsumed bytes at the front of buf
    off_t  base = 0;               // file offset of buf[0]
    auto add = [&](const char* b, const char* e) {
        LineHead h;                // a torn last line is not an object and is skipped
        if (!read_head(b, e, h) || !h.mesh || !images.count(h.img)) return;
        m->lines.push_back({base + (off_t)(b - buf.data()), (size_t)(e - b), h.img});
        int number = (int)m->frames.size();   // stays the position for foreign names
        std::from_chars(h.img.data() + 1, h.img.data() + h.img.size(), number);
        m->frames.push_back({h.t, std::move(h.cond), h.settled, number});
    };
    for (;;) {
        constexpr size_t kRead = 1 << 20, kMaxLine = 8 << 20;
        if (have > kMaxLine) { set_err(err, "This recording is damaged."); return nullptr; }
        buf.resize(std::max(buf.size(), have + kRead));
        const ssize_t r = ::read(m->fd, buf.data() + have, kRead);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        const char* b = buf.data();
        const char* end = buf.data() + have + (size_t)r;
        const char* scan = b + have;
        while (const char* nl = (const char*)std::memchr(scan, '\n', (size_t)(end - scan))) {
            add(b, nl);
            b = scan = nl + 1;
        }
        have = (size_t)(end - b);
        base += (off_t)(b - buf.data());
        std::memmove(buf.data(), b, have);
    }
    if (have > 0) add(buf.data(), buf.data() + have);
    if (m->frames.empty()) { set_err(err, "This recording has no pictures."); return nullptr; }

    const double t0 = m->frames.front().t;
    double prev = 0.0;
    for (size_t i = 0; i < m->frames.size(); ++i) {
        Frame& f = m->frames[i];
        prev = f.t = std::max(prev, f.t - t0);   // time never runs backwards
        if (f.cond.empty()) continue;
        if (m->conds.empty() || m->conds.back().name != f.cond) m->conds.push_back({f.cond, (int)i, (int)i});
        m->conds.back().last = (int)i;
    }
    m->bad.assign(m->frames.size(), 0);
    return std::unique_ptr<Capture>(new Capture(std::move(m)));
}

const std::string& Capture::path() const { return impl_->dir; }
const std::vector<Capture::Frame>& Capture::frames() const { return impl_->frames; }
const std::vector<Capture::Condition>& Capture::conditions() const { return impl_->conds; }

double Capture::seconds() const {
    const size_t n = impl_->frames.size();
    const double last = impl_->frames.back().t;
    return last + (n > 1 ? last / (double)(n - 1) : 1.0 / 30.0);
}

int Capture::frame_at(double seconds) const {
    const auto& f = impl_->frames;
    const auto it = std::upper_bound(f.begin(), f.end(), seconds,
                                     [](double s, const Frame& x) { return s < x.t; });
    return std::max(0, (int)(it - f.begin()) - 1);
}

FramePtr Capture::frame(int i) {
    if (i < 0 || i >= (int)impl_->frames.size()) return nullptr;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->want != i) {
        impl_->want = i;
        impl_->wake.notify_one();
    }
    const auto it = impl_->ready.find(i);
    return it == impl_->ready.end() ? nullptr : it->second;
}

FramePtr Capture::frame_wait(int i) {
    if (i < 0 || i >= (int)impl_->frames.size()) return nullptr;
    std::unique_lock<std::mutex> lk(impl_->mu);
    impl_->want = i;
    impl_->wake.notify_one();
    impl_->done.wait(lk, [&] { return impl_->want != i || impl_->bad[(size_t)i] || impl_->ready.count(i); });
    const auto it = impl_->ready.find(i);
    return it == impl_->ready.end() ? nullptr : it->second;
}

bool Capture::read_raw(int i, json& rec, std::vector<float>& verts,
                       std::vector<uint8_t>& jpeg, std::string* err) const {
    return impl_->read_raw(i, rec, verts, jpeg, err);
}

// ── Recording ────────────────────────────────────────────────────────────────

std::unique_ptr<CaptureWriter> CaptureWriter::create(const std::string& root, std::string* err) {
    auto fail = [&]() -> std::unique_ptr<CaptureWriter> {
        set_err(err, std::string("The recording can't be saved: ") + std::strerror(errno) + ".");
        return nullptr;
    };
    std::error_code ec;
    fs::create_directories(root, ec);
    std::string dir;
    int64_t ts = (int64_t)std::time(nullptr);
    for (int tries = 0;; ++tries, ++ts) {
        dir = root + "/arkit_capture_" + std::to_string(ts);
        if (::mkdir(dir.c_str(), 0700) == 0) break;   // someone's face: owner only
        if (errno != EEXIST || tries == 100) return fail();
    }
    std::unique_ptr<CaptureWriter> w(new CaptureWriter());
    w->dir_ = dir;
    const int fd = ::open((dir + "/frames.jsonl").c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return fail();
    w->lines_ = fdopen(fd, "w");
    return w;
}

CaptureWriter::~CaptureWriter() {
    if (lines_) std::fclose(lines_);
    if (frames_ > 0 || dir_.empty()) return;
    ::unlink((dir_ + "/frames.jsonl").c_str());
    ::rmdir(dir_.c_str());
}

bool CaptureWriter::append(const json& rec, const float* verts, const uint8_t* jpeg, size_t len,
                           std::string* err) {
    char img[32];
    snprintf(img, sizeof(img), "f%04d.jpg", frames_);
    json out;
    for (const char* k : {"t", "w", "h", "model", "view", "proj", "eye_l", "eye_r", "blend",
                          "exposure", "light", "eyes_ms", "cond", "settled"})
        if (const auto it = rec.find(k); it != rec.end()) out[k] = *it;
    out["img"] = img;
    std::string line = out.dump(-1, ' ', false, json::error_handler_t::replace);
    line.pop_back();
    line.reserve(line.size() + (size_t)kFaceFloats * 24);
    line += ",\"verts\":[";
    char num[32];
    for (int i = 0; i < kFaceFloats; ++i) {
        if (i) line += ',';
        line.append(num, (size_t)(std::to_chars(num, num + sizeof(num), verts[i]).ptr - num));
    }
    line += "]}\n";

    const std::string path = dir_ + "/" + img;
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool ok = fd >= 0;
    for (size_t at = 0; ok && at < len;) {
        const ssize_t n = ::write(fd, jpeg + at, len - at);
        if (n < 0 && errno == EINTR) continue;
        ok = n > 0;
        if (ok) at += (size_t)n;
    }
    int e = errno;
    if (fd >= 0 && ::close(fd) != 0 && ok) { ok = false; e = errno; }
    if (ok && (std::fwrite(line.data(), 1, line.size(), lines_) != line.size() || std::fflush(lines_) != 0)) {
        ok = false;
        e = errno;
    }
    if (!ok) {
        ::unlink(path.c_str());
        return set_err(err, std::string("The recording stopped: ") + std::strerror(e) + ".");
    }
    ++frames_;
    return true;
}

}  // namespace makeup

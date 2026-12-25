#include "render.h"
#include "../../gl_compat.h"
#include <imgui.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace studio {

static void make(Texture& t, int w, int h, const void* rgba = nullptr) {
    if (t.id && t.w == w && t.h == h && !rgba) return;
    if (!t.id) glGenTextures(1, &t.id);
    glBindTexture(GL_TEXTURE_2D, t.id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (t.w == w && t.h == h) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    } else {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);   // pictures are opaque
        t.w = w; t.h = h;
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}
static void drop(Texture& t) { if (t.id) glDeleteTextures(1, &t.id); t = {}; }

// Two framebuffers for copies and read-back; the caller's binding is put back.
struct Framebuffers {
    GLint draw = 0, read = 0;
    static GLuint& id(int i) { static GLuint f[2] = {}; if (!f[0]) glGenFramebuffers(2, f); return f[i]; }
    Framebuffers() { glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw); glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read); }
    ~Framebuffers() { glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)draw); glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read); }
    static void from(unsigned tex) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, id(0));
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    }
    static void to(unsigned tex) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, id(1));
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    }
};

static void copy(const Texture& a, int ax0, int ay0, int ax1, int ay1, unsigned b, int bw, int bh) {
    const Framebuffers fb;
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    fb.from(a.id);
    fb.to(b);
    glBlitFramebuffer(ax0, ay0, ax1, ay1, 0, 0, bw, bh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

// ── Stage ────────────────────────────────────────────────────────────────────

void StagePicture::draw(Session& s, const std::string& look, uint64_t revision, int slot, Texture& into, Key& key) {
    Key want{frame_.get(), look, s.solo, revision, s.amount, !s.moving()};
    if (into.id && want == key) return;
    key = std::move(want);
    make(into, frame_->w, frame_->h);
    makeup::RenderOptions opt;
    opt.amount = s.amount;
    opt.solo = s.solo;
    opt.time_s = frame_->t;
    opt.still = key.still;
    opt.slot = slot;
    if (!makeup::gl_render(camera_.id, into.id, frame_->w, frame_->h, frame_->face, look, opt, &status_))
        copy(camera_, 0, 0, camera_.w, camera_.h, into.id, into.w, into.h);
}

void StagePicture::update(Session& s) {
    if (s.frame() != frame_) {
        frame_ = s.frame();
        if (frame_) make(camera_, frame_->w, frame_->h, frame_->rgba.get());
    }
    if (!frame_) return;
    draw(s, s.look(), s.revision(), 0, worn_, worn_key_);
    if (s.compare == Compare::Saved) {
        if (held_look_ != s.look() || held_revision_ != s.revision()) {
            json saved;
            if (!makeup::saved(s.look(), saved)) saved = s.doc();
            makeup::hold(":compare", saved, nullptr);
            held_look_ = s.look();
            held_revision_ = s.revision();
        }
        draw(s, ":compare", held_revision_, 2, other_, other_key_);
    } else if (s.compare == Compare::Look && !s.compare_look.empty()) {
        draw(s, s.compare_look, makeup::revision(s.compare_look), 2, other_, other_key_);
    }
}

void StagePicture::release() {
    for (Texture* t : {&camera_, &worn_, &other_}) drop(*t);
    frame_.reset();
}

bool StagePicture::pixel(bool worn, int x, int y, float rgb[3]) const {
    const Texture& t = worn ? worn_ : camera_;
    constexpr int kSide = 5;
    if (!t.id || t.w < kSide || t.h < kSide) return false;
    x = std::clamp(x - kSide / 2, 0, t.w - kSide);
    y = std::clamp(y - kSide / 2, 0, t.h - kSide);
    uint8_t px[kSide * kSide * 4];
    const Framebuffers fb;
    fb.from(t.id);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(x, y, kSide, kSide, GL_RGBA, GL_UNSIGNED_BYTE, px);
    for (int c = 0; c < 3; ++c) {
        int sum = 0;
        for (int i = 0; i < kSide * kSide; ++i) sum += px[i * 4 + c];
        rgb[c] = (float)sum / (255.f * kSide * kSide);
    }
    return true;
}

bool StagePicture::skin(float rgb[3]) const {
    makeup::PictureBox eyes, lips;
    if (!frame_ || !makeup::picture_box(frame_->face, "eyes", eyes) || !makeup::picture_box(frame_->face, "lips", lips)) return false;
    // Beside the nose, between the under-eye and the mouth.
    const float y = eyes.y1 + (lips.y0 - eyes.y1) * 0.35f, w = lips.x1 - lips.x0;
    const int half = std::max(2, (int)(w * 0.08f));
    double sum[3] = {};
    int n = 0;
    for (float x : {lips.x0 - 0.2f * w, lips.x1 + 0.2f * w})
        for (int j = (int)y - half; j <= (int)y + half; ++j)
            for (int i = (int)x - half; i <= (int)x + half; ++i) {
                if (i < 0 || j < 0 || i >= frame_->w || j >= frame_->h) continue;
                const uint8_t* p = &frame_->rgba[((size_t)j * (size_t)frame_->w + (size_t)i) * 4];
                for (int c = 0; c < 3; ++c) sum[c] += p[c];
                ++n;
            }
    if (!n) return false;
    for (int c = 0; c < 3; ++c) rgb[c] = (float)(sum[c] / n / 255.0);
    return true;
}

bool StagePicture::still(Session& s, bool before_after, std::vector<uint8_t>& rgba, int& w, int& h) {
    update(s);
    if (!frame_) return false;
    // What is saved is the whole look, whatever is soloed on screen.
    std::string solo;
    std::swap(solo, s.solo);
    draw(s, s.look(), s.revision(), 0, worn_, worn_key_);
    std::swap(solo, s.solo);
    const int fw = frame_->w;
    h = frame_->h;
    w = before_after ? fw * 2 : fw;
    std::vector<uint8_t> made((size_t)fw * (size_t)h * 4);
    glBindTexture(GL_TEXTURE_2D, worn_.id);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, made.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    if (before_after) {
        rgba.resize((size_t)w * (size_t)h * 4);
        const size_t row = (size_t)fw * 4;
        for (size_t y = 0; y < (size_t)h; ++y) {
            std::memcpy(&rgba[y * row * 2], &frame_->rgba[y * row], row);
            std::memcpy(&rgba[y * row * 2 + row], &made[y * row], row);
        }
    } else {
        rgba = std::move(made);
    }
    for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
    return true;
}

// ── Look cards ───────────────────────────────────────────────────────────────

// Facing the camera with open eyes.
static bool good_face(const ARKitFace3D& f) {
    if (!f.valid) return false;
    const float open = 0.5f * (f.verts[kArkitUpper[0][5]][1] - f.verts[kArkitLower[0][6]][1] +
                               f.verts[kArkitUpper[1][5]][1] - f.verts[kArkitLower[1][6]][1]);
    // The face's own forward axis against the direction to the camera.
    float z = 0.f;
    for (int k = 0; k < 3; ++k) z += f.view[k * 4 + 2] * f.model[8 + k];
    return z > 0.94f && open > 0.006f;
}

void Cards::take_face(Session& s) {
    face_ = s.frame();
    ++face_no_;
    rested_ = 0.0;
}

void Cards::begin(Session& s, bool editing) {
    editing_ = editing;
    pending_ = false;
    current_ = s.look();
    for (auto& [id, e] : cards_) e.wanted = false;
    if (epoch_ != s.source_epoch()) {              // another person or place
        epoch_ = s.source_epoch();
        face_.reset();
        resting_.reset();
        rested_ = 0.0;
    }
    const auto& f = s.frame();
    if (!f || !f->face.valid || f == face_) return;
    // The first good frame of a source, then whichever frame she stops on.
    if (!face_) {
        rested_ += ImGui::GetIO().DeltaTime;
        if (!s.moving() || good_face(f->face) || rested_ > 3.0) take_face(s);
        return;
    }
    if (s.moving() || f != resting_) { resting_ = f; rested_ = 0.0; return; }
    rested_ += ImGui::GetIO().DeltaTime;
    if (rested_ > 0.5) take_face(s);
    else pending_ = true;
}

unsigned Cards::get(const std::string& look) {
    Entry& e = cards_[look];
    e.wanted = true;
    return e.tex;
}

void Cards::draw_pending() {
    if (!face_) return;
    using clock = std::chrono::steady_clock;
    const auto start = clock::now();
    makeup::PictureBox b;
    if (!makeup::picture_box(face_->face, "face", b)) return;
    // Head and a little hair around it, in the card's shape.
    const float ch = std::min((b.y1 - b.y0) * 1.42f, (float)face_->h), cw = std::min(ch * kW / kH, (float)face_->w);
    const float cx = std::clamp((b.x0 + b.x1) * 0.5f, cw * 0.5f, (float)face_->w - cw * 0.5f);
    const float cy = std::clamp(b.y0 + (b.y1 - b.y0) * 0.44f, ch * 0.5f, (float)face_->h - ch * 0.5f);
    const float k = std::min(1.f, (float)kW / cw);
    const int w = std::max(16, (int)std::lround((float)face_->w * k)), h = std::max(16, (int)std::lround((float)face_->h * k));

    for (auto it = cards_.begin(); it != cards_.end();) {
        auto& [id, e] = *it;
        const uint64_t rev = makeup::revision(id);
        if (rev == 0) {                            // deleted
            if (e.tex) glDeleteTextures(1, &e.tex);
            it = cards_.erase(it);
            continue;
        }
        ++it;
        if (!e.wanted || (e.tex && e.revision == rev && e.face == face_no_)) continue;
        if (editing_ && id == current_ && e.tex) { pending_ = true; continue; }
        if (std::chrono::duration<double, std::milli>(clock::now() - start).count() > 4.0) { pending_ = true; break; }
        if (small_face_ != face_no_) {
            Texture full;
            make(full, face_->w, face_->h, face_->rgba.get());
            make(small_, w, h);
            make(drawn_, w, h);
            copy(full, 0, 0, full.w, full.h, small_.id, w, h);
            drop(full);
            small_face_ = face_no_;
        }
        makeup::RenderOptions opt;
        opt.still = true;
        opt.slot = 1;
        const char* status = "";
        const bool ok = makeup::gl_render(small_.id, drawn_.id, w, h, face_->face, id, opt, &status);
        if (!e.tex) { Texture t; make(t, kW, kH); e.tex = t.id; }
        copy(ok ? drawn_ : small_, (int)((cx - cw * 0.5f) * k), (int)((cy - ch * 0.5f) * k),
             (int)((cx + cw * 0.5f) * k), (int)((cy + ch * 0.5f) * k), e.tex, kW, kH);
        e.revision = rev;
        e.face = face_no_;
    }
}

void Cards::release() {
    for (auto& [id, e] : cards_) if (e.tex) glDeleteTextures(1, &e.tex);
    cards_.clear();
    drop(small_);
    drop(drawn_);
    face_.reset();
    resting_.reset();
}

// ── Captures ─────────────────────────────────────────────────────────────────

Texture CapturePictures::get(const std::string& path) {
    auto it = made_.find(path);
    if (it != made_.end()) return it->second;
    if (std::find(wanted_.begin(), wanted_.end(), path) == wanted_.end()) wanted_.push_back(path);
    return {};
}
void CapturePictures::draw_pending() {
    if (wanted_.empty()) return;
    const std::string path = wanted_.back();
    wanted_.pop_back();
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    Texture t;
    if (makeup::capture_thumbnail(path, 160, rgba, w, h)) make(t, w, h, rgba.data());
    made_[path] = t;
}
void CapturePictures::release() {
    for (auto& [p, t] : made_) drop(t);
    made_.clear();
}

}  // namespace studio

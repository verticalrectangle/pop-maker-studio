#include "view.h"
#include <algorithm>
#include <cmath>

namespace studio {

using makeup::PictureBox;

void View::resize(float sw, float sh, float pw, float ph) {
    if (pw_ > 1.f && (pw != pw_ || ph != ph_)) {
        have_box_ = false;                         // another source: its face is elsewhere
        glide_ = 1.f;
    }
    sw_ = std::max(sw, 1.f); sh_ = std::max(sh, 1.f);
    pw_ = std::max(pw, 1.f); ph_ = std::max(ph, 1.f);
}

PictureBox View::anchor() const {
    if (part_.empty() || !have_box_) return {0.f, 0.f, pw_, ph_};
    return box_;
}

float View::fit_scale() const { return std::min(sw_ / pw_, sh_ / ph_); }

View::Pose View::target() const {
    const PictureBox a = anchor();
    const float w = std::max(a.x1 - a.x0, 1.f), h = std::max(a.y1 - a.y0, 1.f);
    const float air = part_.empty() || !have_box_ ? 1.f : part_ == "face" ? 0.92f : 0.8f;
    return {(a.x0 + a.x1) * 0.5f + rel_.x * w, (a.y0 + a.y1) * 0.5f + rel_.y * h,
            std::clamp(std::min(sw_ / w, sh_ / h) * air * rel_zoom_, fit_scale() * 0.5f, kMaxScale)};
}

View::Pose View::pose() const {
    const Pose t = target();
    if (glide_ >= 1.f) return t;
    const float k = 1.f - std::pow(1.f - glide_, 3.f);
    return {from_.cx + (t.cx - from_.cx) * k, from_.cy + (t.cy - from_.cy) * k,
            from_.scale * std::pow(t.scale / from_.scale, k)};
}

void View::adopt(Pose p) {
    // Some of the picture always stays in the middle of the stage.
    p.cx = std::clamp(p.cx, 0.f, pw_);
    p.cy = std::clamp(p.cy, 0.f, ph_);
    p.scale = std::clamp(p.scale, fit_scale() * 0.5f, kMaxScale);
    const PictureBox a = anchor();
    const float w = std::max(a.x1 - a.x0, 1.f), h = std::max(a.y1 - a.y0, 1.f);
    rel_ = {(p.cx - (a.x0 + a.x1) * 0.5f) / w, (p.cy - (a.y0 + a.y1) * 0.5f) / h};
    rel_zoom_ = 1.f;
    rel_zoom_ = p.scale / target().scale;
    glide_ = 1.f;
}

void View::start_glide() { from_ = pose(); glide_ = 0.f; }

void View::show(const std::string& part) {
    start_glide();
    if (part != part_) have_box_ = false;
    part_ = part;
    rel_ = {};
    rel_zoom_ = 1.f;
}

void View::follow(const PictureBox* box, float dt, bool snap) {
    if (glide_ < 1.f) glide_ = std::min(1.f, glide_ + dt / 0.26f);
    if (part_.empty() || !box) return;
    const float jump = std::hypot(box->x0 + box->x1 - box_.x0 - box_.x1, box->y0 + box->y1 - box_.y0 - box_.y1) * 0.5f;
    if (!have_box_ || snap || jump > 0.35f * (box_.x1 - box_.x0)) {
        box_ = *box;
        have_box_ = true;
        return;
    }
    // The centre keeps up with the head; the size drifts, so blinking or talking
    // does not make the picture breathe.
    const float kc = 1.f - std::exp(-dt / 0.05f), ks = 1.f - std::exp(-dt / 0.5f);
    auto ease = [](float a, float b, float k) { return a + (b - a) * k; };
    const float cx = ease(box_.x0 + box_.x1, box->x0 + box->x1, kc) * 0.5f, cy = ease(box_.y0 + box_.y1, box->y0 + box->y1, kc) * 0.5f;
    const float w = ease(box_.x1 - box_.x0, box->x1 - box->x0, ks) * 0.5f, h = ease(box_.y1 - box_.y0, box->y1 - box->y0, ks) * 0.5f;
    box_ = {cx - w, cy - h, cx + w, cy + h};
}

void View::zoom_at(Point s, float factor) {
    const Pose p = pose();
    const Point under = to_picture(s);
    const float scale = std::clamp(p.scale * factor, fit_scale() * 0.5f, kMaxScale);
    adopt({under.x - (s.x - sw_ * 0.5f) / scale, under.y - (s.y - sh_ * 0.5f) / scale, scale});
}
void View::zoom_to(float scale) {
    Pose p = pose();
    p.scale = scale;
    adopt(p);
}
void View::pan(float dx, float dy) {
    Pose p = pose();
    adopt({p.cx - dx / p.scale, p.cy - dy / p.scale, p.scale});
}

float View::scale() const { return pose().scale; }
Point View::to_stage(Point q) const {
    const Pose p = pose();
    return {(q.x - p.cx) * p.scale + sw_ * 0.5f, (q.y - p.cy) * p.scale + sh_ * 0.5f};
}
Point View::to_picture(Point s) const {
    const Pose p = pose();
    return {(s.x - sw_ * 0.5f) / p.scale + p.cx, (s.y - sh_ * 0.5f) / p.scale + p.cy};
}

}  // namespace studio

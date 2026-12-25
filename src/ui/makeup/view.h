#pragma once
// view.h — what part of the picture the stage shows. The view hangs on an
// anchor: the whole picture, or a part of the face that it keeps in place while
// the head moves. Zooming and panning by hand happens relative to that anchor.
#include "../../makeup/makeup.h"
#include <string>

namespace studio {

struct Point { float x = 0.f, y = 0.f; };

class View {
public:
    static constexpr float kMaxScale = 24.f;       // screen units per picture pixel

    // The stage's size and the picture's; call every frame before the rest.
    void resize(float stage_w, float stage_h, float picture_w, float picture_h);
    // "" = the whole picture, or a part picture_box() knows. Glides there.
    void show(const std::string& part);
    const std::string& part() const { return part_; }
    bool moved() const { return rel_zoom_ != 1.f || rel_.x != 0.f || rel_.y != 0.f; }

    // The followed part on the frame being shown; null when it cannot be seen,
    // which holds the view still. `snap` skips the smoothing (scrubbing).
    void follow(const makeup::PictureBox* box, float dt, bool snap);

    void zoom_at(Point stage, float factor);       // the point under the pointer stays put
    void zoom_to(float scale);                     // about the centre
    void pan(float dx, float dy);                  // stage units

    float scale() const;                           // stage units per picture pixel
    float fit_scale() const;                       // the whole picture's
    Point to_stage(Point picture) const;
    Point to_picture(Point stage) const;
    bool  gliding() const { return glide_ < 1.f; }

private:
    struct Pose { float cx, cy, scale; };
    makeup::PictureBox anchor() const;
    Pose target() const;
    Pose pose() const;
    void adopt(Pose p);                            // expresses p relative to the anchor
    void start_glide();

    float sw_ = 1.f, sh_ = 1.f, pw_ = 1.f, ph_ = 1.f;
    std::string part_;
    makeup::PictureBox box_{};
    bool  have_box_ = false;
    Point rel_{};                                  // from the anchor's centre, in anchor sizes
    float rel_zoom_ = 1.f;                         // 1 = the anchor fills the stage
    Pose  from_{};
    float glide_ = 1.f;                            // 0 → 1 between from_ and the target
};

}  // namespace studio

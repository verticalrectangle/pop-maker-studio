#pragma once
#include "../kit/kit.h"
#include <string>

namespace tl {

// One row of pictures inside a clip. Positions are UI units on screen.
struct Film {
    const std::string* path;
    float clip_x0, clip_x1;             // the whole clip, also where it is off screen
    float x0, x1, y0, y1;               // the part to draw
    float zoom, speed, in_point;
    float loop_secs = 0.f;              // above 0: the source repeats
    float crop_l = 0.f, crop_t = 0.f, crop_r = 0.f, crop_b = 0.f;
    bool  flip_h = false, flip_v = false;
    float rounding = 0.f;
    ImDrawFlags corners = ImDrawFlags_RoundCornersNone;
};

void film_begin_frame();                // uploads what is ready, asks for what the last frame missed
void film_draw(ImDrawList* dl, const Film& f);
bool film_busy();                       // pictures are on their way or fading in

}  // namespace tl

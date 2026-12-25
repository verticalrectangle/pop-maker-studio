// Product icons. The icon font has no lips, lashes or brows, so the shelf draws
// its own set: single strokes in a 20-unit box, the weight of the font's icons.
#include "ui.h"
#include <cmath>

namespace studio {

namespace {
struct Pen {
    ImDrawList* dl;
    ImVec2 o;
    float k;
    ImU32 col;
    ImVec2 at(float x, float y) const { return {o.x + x * k, o.y + y * k}; }
    float w() const { return 1.35f * k; }
    void move(float x, float y) const { dl->PathLineTo(at(x, y)); }
    void curve(float a, float b, float c, float d, float x, float y) const { dl->PathBezierCubicCurveTo(at(a, b), at(c, d), at(x, y), 14); }
    void stroke(bool closed = false) const { dl->PathStroke(col, closed ? ImDrawFlags_Closed : 0, w()); }
    void line(float x0, float y0, float x1, float y1) const { dl->AddLine(at(x0, y0), at(x1, y1), col, w()); }
    void dot(float x, float y, float r) const { dl->AddCircleFilled(at(x, y), r * k, col, 12); }
    void circle(float x, float y, float r) const { dl->AddCircle(at(x, y), r * k, col, 24, w()); }
};
}

void product_icon(ImDrawList* dl, const std::string& key, ImVec2 c, float size, ImU32 col) {
    const Pen p{dl, {c.x - size * 0.5f, c.y - size * 0.5f}, size / 20.f, ImGui::GetColorU32(col)};
    if (key == "lips") {
        p.move(2.f, 10.f); p.curve(5.f, 6.5f, 7.f, 4.8f, 10.f, 6.6f); p.curve(13.f, 4.8f, 15.f, 6.5f, 18.f, 10.f);
        p.curve(15.f, 14.4f, 12.6f, 15.6f, 10.f, 15.6f); p.curve(7.4f, 15.6f, 5.f, 14.4f, 2.f, 10.f); p.stroke(true);
        p.move(2.4f, 10.f); p.curve(6.f, 10.8f, 8.f, 9.3f, 10.f, 10.2f); p.curve(12.f, 9.3f, 14.f, 10.8f, 17.6f, 10.f); p.stroke();
    } else if (key == "lashes") {
        p.move(2.5f, 9.f); p.curve(6.f, 14.2f, 14.f, 14.2f, 17.5f, 9.f); p.stroke();
        p.line(4.6f, 11.4f, 3.f, 13.8f); p.line(8.f, 12.8f, 7.2f, 15.8f); p.line(12.f, 12.8f, 12.8f, 15.8f); p.line(15.4f, 11.4f, 17.f, 13.8f);
    } else if (key == "brows") {
        p.move(2.f, 13.f); p.curve(6.f, 7.f, 12.f, 5.4f, 18.f, 10.4f); p.curve(12.f, 8.2f, 7.f, 9.6f, 2.f, 13.f); p.stroke(true);
    } else if (key == "liner") {
        p.move(2.f, 13.f); p.curve(5.f, 7.f, 11.f, 6.6f, 14.6f, 10.6f); p.move(18.4f, 6.f); p.stroke();
        p.move(18.4f, 6.f); p.curve(16.6f, 9.4f, 15.f, 11.6f, 12.6f, 12.6f); p.stroke();
        p.circle(8.4f, 12.4f, 2.f);
    } else if (key == "eyeshadow") {
        p.move(2.f, 12.6f); p.curve(5.f, 5.f, 15.f, 5.f, 18.f, 12.6f); p.stroke();
        p.move(2.f, 12.6f); p.curve(6.f, 9.f, 14.f, 9.f, 18.f, 12.6f); p.curve(14.f, 16.4f, 6.f, 16.4f, 2.f, 12.6f); p.stroke();
        p.dot(10.f, 12.8f, 1.8f);
    } else if (key == "blush") {
        // A round brush.
        p.move(6.4f, 9.4f); p.curve(4.f, 6.f, 7.f, 2.4f, 10.f, 2.4f); p.curve(13.f, 2.4f, 16.f, 6.f, 13.6f, 9.4f); p.stroke(true);
        p.line(7.6f, 11.8f, 12.4f, 11.8f); p.line(10.f, 12.4f, 10.f, 17.8f);
    } else if (key == "contour") {
        // A cheekbone in a face.
        p.move(4.f, 6.f); p.curve(4.f, 14.f, 7.f, 18.f, 10.f, 18.f); p.curve(13.f, 18.f, 16.f, 14.f, 16.f, 6.f); p.stroke();
        p.move(4.6f, 9.f); p.curve(6.f, 10.f, 7.6f, 11.4f, 8.2f, 13.6f); p.stroke();
        p.move(15.4f, 9.f); p.curve(14.f, 10.f, 12.4f, 11.4f, 11.8f, 13.6f); p.stroke();
    } else if (key == "highlight") {
        p.move(10.f, 2.6f); p.curve(10.6f, 7.6f, 12.4f, 9.4f, 17.4f, 10.f); p.curve(12.4f, 10.6f, 10.6f, 12.4f, 10.f, 17.4f);
        p.curve(9.4f, 12.4f, 7.6f, 10.6f, 2.6f, 10.f); p.curve(7.6f, 9.4f, 9.4f, 7.6f, 10.f, 2.6f); p.stroke(true);
    } else if (key == "freckles") {
        p.dot(4.f, 8.f, 1.f); p.dot(7.2f, 11.f, 1.3f); p.dot(8.4f, 7.2f, .8f); p.dot(11.4f, 9.6f, 1.f);
        p.dot(13.f, 12.8f, 1.2f); p.dot(15.8f, 8.4f, 1.f); p.dot(10.f, 14.f, .8f); p.dot(5.f, 13.8f, .8f); p.dot(13.8f, 6.f, .8f);
    } else {
        // Skin: a drop.
        p.move(10.f, 2.4f); p.curve(13.f, 6.4f, 15.6f, 9.f, 15.6f, 12.4f); p.curve(15.6f, 15.6f, 13.f, 17.8f, 10.f, 17.8f);
        p.curve(7.f, 17.8f, 4.4f, 15.6f, 4.4f, 12.4f); p.curve(4.4f, 9.f, 7.f, 6.4f, 10.f, 2.4f); p.stroke(true);
        p.move(7.2f, 12.8f); p.curve(7.4f, 14.2f, 8.4f, 15.f, 9.8f, 15.2f); p.stroke();
    }
}

}  // namespace studio

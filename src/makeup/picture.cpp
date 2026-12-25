// picture.cpp — where the parts of a face and a look's placement sit on a
// frame: boxes to zoom to, points to drag (makeup.h "On the picture").
//
// A handle's pixels come from the same geometry the renderer paints with, and
// its response to each setting is measured by nudging that setting, so an
// editor needs to know nothing about millimetres, head pose or the lens.
#include "frame.h"
#include "generated/arkit_canonical.h"
#include "look.h"
#include "regions.h"
#include <algorithm>
#include <cmath>
#include <functional>

namespace makeup {
namespace {

struct P2 { float x = 0.f, y = 0.f; };

// Picture pixels of the wearer's skin under a point of the canonical head.
class Surface {
public:
    explicit Surface(const ARKitFace3D& f) : f_(f) {
        float mv[16];
        mul(f.view, f.model, mv);
        mul(f.proj, mv, mvp_);
        px_mm_ = f.proj[5] * (float)f.h * 0.5f / std::max(-mv[14], 0.05f) * 1e-3f;
    }
    P2 vertex(const float* v) const {
        const float cx = mvp_[0] * v[0] + mvp_[4] * v[1] + mvp_[8] * v[2] + mvp_[12];
        const float cy = mvp_[1] * v[0] + mvp_[5] * v[1] + mvp_[9] * v[2] + mvp_[13];
        const float cw = std::max(mvp_[3] * v[0] + mvp_[7] * v[1] + mvp_[11] * v[2] + mvp_[15], 1e-4f);
        return {(cx / cw * 0.5f + 0.5f) * (float)f_.w, (0.5f - cy / cw * 0.5f) * (float)f_.h};
    }
    // (x, y) in mm on the canonical head, seen from the front. `facing` tells
    // whether that skin is turned toward the camera enough to work on.
    P2 at(float x, float y, bool* facing = nullptr) const {
        float best = -1e9f, v[3] = {}, area = 1.f;
        const uint16_t* hit = nullptr;
        for (const auto& t : k_arkit_tris) {
            const float *a = k_arkit_canonical[t[0]], *b = k_arkit_canonical[t[1]], *c = k_arkit_canonical[t[2]];
            const float det = (b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]);
            if (std::fabs(det) < 1e-6f) continue;
            const float u = ((x - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (y - a[1])) / det;
            const float w = ((b[0] - a[0]) * (y - a[1]) - (x - a[0]) * (b[1] - a[1])) / det;
            if (u < 0.f || w < 0.f || u + w > 1.f) continue;
            const float z = a[2] + (b[2] - a[2]) * u + (c[2] - a[2]) * w;
            if (z <= best) continue;
            best = z;
            hit = t;
            area = det;
            for (int k = 0; k < 3; ++k)
                v[k] = f_.verts[t[0]][k] * (1.f - u - w) + f_.verts[t[1]][k] * u + f_.verts[t[2]][k] * w;
        }
        if (hit) {
            if (facing) {
                // Its size on the picture against its size seen from the front.
                const P2 a = vertex(f_.verts[hit[0]]), b = vertex(f_.verts[hit[1]]), c = vertex(f_.verts[hit[2]]);
                const float seen = (c.x - a.x) * (b.y - a.y) - (b.x - a.x) * (c.y - a.y);
                *facing = seen > 0.3f * area * px_mm_ * px_mm_;
            }
            return vertex(v);
        }
        if (facing) *facing = false;
        // Off the mesh (over the eyeball, past the ear): the nearest vertex and
        // the canonical offset from it.
        int n = 0;
        float bd = 1e9f;
        for (int i = 0; i < ARKIT_NPTS; ++i) {
            const float* c = k_arkit_canonical[i];
            const float d = std::hypot(c[0] - x, c[1] - y) - 0.02f * c[2];
            if (d < bd) { bd = d; n = i; }
        }
        const float q[3] = {f_.verts[n][0] + (x - k_arkit_canonical[n][0]) * 1e-3f,
                            f_.verts[n][1] + (y - k_arkit_canonical[n][1]) * 1e-3f, f_.verts[n][2]};
        return vertex(q);
    }

private:
    static void mul(const float* a, const float* b, float* out) {
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) {
                out[c * 4 + r] = 0.f;
                for (int k = 0; k < 4; ++k) out[c * 4 + r] += a[k * 4 + r] * b[c * 4 + k];
            }
    }
    const ARKitFace3D& f_;
    float mvp_[16], px_mm_ = 1.f;
};

json::json_pointer pointer(const char* path) {
    std::string p = "/";
    for (const char* c = path; *c; ++c) p += *c == '.' ? '/' : *c;
    return json::json_pointer(p);
}

const ParamDesc* setting(const char* path) {
    for (const auto& s : schema())
        for (const auto& p : s.params)
            if (std::string(p.path) == path) return &p;
    return nullptr;
}

}  // namespace

bool picture_box(const ARKitFace3D& face, const std::string& part, PictureBox& out) {
    if (!face.valid) return false;
    const Surface s(face);
    PictureBox b{1e9f, 1e9f, -1e9f, -1e9f};
    auto add = [&](P2 p) {
        b.x0 = std::min(b.x0, p.x); b.x1 = std::max(b.x1, p.x);
        b.y0 = std::min(b.y0, p.y); b.y1 = std::max(b.y1, p.y);
    };
    if (part == "face") {
        for (int i = 0; i < ARKIT_NPTS; ++i) add(s.vertex(face.verts[i]));
    } else if (part == "eyes") {
        // Brows to the cheekbones: everything eye makeup touches.
        for (float x : {-52.f, 0.f, 52.f}) for (float y : {6.f, 46.f}) add(s.at(x, y));
        for (const auto& eye : kArkitUpper) for (int v : eye) add(s.vertex(face.verts[v]));
    } else if (part == "lips") {
        for (const auto& row : {head_topology().upper_lip[1], head_topology().lower_lip[1]})
            for (int v : row) add(s.vertex(face.verts[v]));
    } else if (part == "cheeks") {
        for (float x : {-60.f, 60.f}) for (float y : {-34.f, 26.f}) add(s.at(x, y));
    } else {
        return false;
    }
    out = b;
    return true;
}

std::vector<Handle> handles(const ARKitFace3D& face, const std::string& look_id, const std::string& section) {
    std::vector<Handle> out;
    const auto snap = snapshot(look_id);
    if (!snap || !face.valid) return out;
    const Look& look = snap->look;
    const Surface s(face);

    // `field` and `step` name the value to nudge; the step is small enough to
    // stay on the same patch of skin and large enough to survive float noise.
    struct Knob { const char* path; std::function<float&(Look&)> field; float step; };
    auto add = [&](const char* id, const char* label, int side, const std::function<P2(const Look&)>& where,
                   std::initializer_list<Knob> knobs) {
        Handle h;
        h.id = id; h.label = label; h.side = side;
        const P2 p = where(look);
        h.x = p.x; h.y = p.y;
        int k = 0;
        for (const Knob& n : knobs) {
            Look moved = look;
            n.field(moved) += n.step;
            const P2 q = where(moved);
            h.param[k] = n.path;
            h.d[k][0] = (q.x - p.x) / n.step;
            h.d[k][1] = (q.y - p.y) / n.step;
            ++k;
        }
        out.push_back(h);
    };

    for (int side = 0; side < 2; ++side) {
        const float m = side == 0 ? -1.f : 1.f;    // the person's right has x < 0
        bool facing = true;
        s.at(m * (section == "blush" || section == "contour" ? 50.f : 36.f), section == "contour" ? -12.f : 8.f, &facing);
        if (!facing) continue;
        if (section == "blush") {
            add("blush.place", "Position", side,
                [&](const Look& L) { const BlushPatch b = blush_patch(L); return s.at(m * b.x, b.y); },
                {{"blush.out_mm", [](Look& L) -> float& { return L.blush.out_mm; }, 1.f},
                 {"blush.up_mm", [](Look& L) -> float& { return L.blush.up_mm; }, 1.f}});
            add("blush.size", "Size and angle", side,
                [&](const Look& L) {
                    const BlushPatch b = blush_patch(L);
                    const float r = b.angle * 3.14159265f / 180.f;
                    return s.at(m * (b.x + b.a * std::cos(r)), b.y + b.a * std::sin(r));
                },
                {{"blush.size", [](Look& L) -> float& { return L.blush.size; }, 0.05f},
                 {"blush.angle", [](Look& L) -> float& { return L.blush.angle; }, 4.f}});
        } else if (section == "contour") {
            add("contour.place", "Cheek height", side,
                [&](const Look& L) {
                    const ContourLine c = contour_line(L);
                    return s.at(m * 0.5f * (c.x0 + c.x1), 0.5f * (c.y0 + c.y1));
                },
                {{"contour.up_mm", [](Look& L) -> float& { return L.contour.up_mm; }, 1.f}});
            add("contour.angle", "Cheek angle", side,
                [&](const Look& L) { const ContourLine c = contour_line(L); return s.at(m * c.x0, c.y0); },
                {{"contour.angle", [](Look& L) -> float& { return L.contour.angle; }, 2.f}});
        } else if (section == "shadow") {
            // Heights are measured up from the lash line; the outer reach
            // leaves the corner toward the end of the brow (regions.cpp).
            const float* mid = k_arkit_canonical[kArkitUpper[side][5]];
            const float* outer = k_arkit_canonical[kArkitUpper[side][0]];
            add("shadow.crease", "Crease height", side,
                [&](const Look& L) { return s.at(mid[0], mid[1] + L.shadow.zone[kCrease].size_mm); },
                {{"shadow.crease.height_mm", [](Look& L) -> float& { return L.shadow.zone[kCrease].size_mm; }, 1.f}});
            add("shadow.outer", "Outer reach", side,
                [&](const Look& L) {
                    const float r = L.shadow.zone[kOuter].size_mm;
                    return s.at(outer[0] + m * 0.8f * r, outer[1] + 2.f + 0.55f * r);
                },
                {{"shadow.outer.reach_mm", [](Look& L) -> float& { return L.shadow.zone[kOuter].size_mm; }, 1.f}});
        } else if (section == "liner") {
            // The renderer's own stroke: its last point is the tip.
            auto tip = [&](const Look& L) {
                static thread_local FrameBuilder f;
                Look only = L;
                keep_only(only, "liner");
                only.liner.amount = std::max(only.liner.amount, 0.01f);
                RenderOptions still;
                still.still = true;
                f.build(face, only, still, {face.w, face.h, true});
                const Vec4& p = f.u.stroke[side][kStrokePts - 1];
                return P2{p.x, p.y};
            };
            add("liner.wing", "Wing", side, tip,
                {{"liner.wing_mm", [](Look& L) -> float& { return L.liner.wing_mm; }, 1.f},
                 {"liner.wing_angle", [](Look& L) -> float& { return L.liner.wing_angle; }, 4.f}});
        }
    }
    if (section == "lips" && face.lips.measured) {
        // The middle of the lower lip's edge, moved out along the chin line.
        const float* edge = face.lips.outer[1][kLipPts / 2];
        const float* top = face.lips.outer[0][kLipPts / 2];
        float dir[3], len = 0.f;
        for (int k = 0; k < 3; ++k) { dir[k] = edge[k] - top[k]; len += dir[k] * dir[k]; }
        len = std::max(std::sqrt(len), 1e-6f);
        add("lips.edge", "Overline", 2,
            [&](const Look& L) {
                float v[3];
                for (int k = 0; k < 3; ++k) v[k] = edge[k] + dir[k] / len * L.lips.overline_mm * 1e-3f;
                return s.vertex(v);
            },
            {{"lips.overline_mm", [](Look& L) -> float& { return L.lips.overline_mm; }, 0.5f}});
    }
    return out;
}

// One step toward the pointer. An editor calls it every frame with what is left
// of the way, so a step may be short: capped, it cannot overshoot where the
// skin curves away and the response measured here stops being true.
json drag(const Handle& h, const std::string& look_id, float dx, float dy) {
    json doc, out = json::object();
    if (!h.param[0] || !get(look_id, doc)) return out;
    float step[2] = {};
    const float *a = h.d[0], *b = h.d[1];
    const float aa = a[0] * a[0] + a[1] * a[1], bb = b[0] * b[0] + b[1] * b[1], ab = a[0] * b[0] + a[1] * b[1];
    const float da = a[0] * dx + a[1] * dy, db = b[0] * dx + b[1] * dy;
    // Least squares; settings that move the point the same way (a wing seen from
    // the side) share the drag instead of fighting over it.
    const float ra = aa * 1.001f + 1e-9f, rb = bb * 1.001f + 1e-9f, det = ra * rb - ab * ab;
    if (h.param[1] && det > 0.02f * ra * rb) {
        step[0] = (da * rb - db * ab) / det;
        step[1] = (db * ra - da * ab) / det;
    } else {
        step[0] = da / ra;
    }
    for (int k = 0; k < 2; ++k) {
        if (!h.param[k]) continue;
        const ParamDesc* p = setting(h.param[k]);
        const float now = doc.at(pointer(h.param[k])).get<float>();
        const float most = 0.15f * (p->max - p->min);
        const float next = std::clamp(now + std::clamp(step[k], -most, most), p->min, p->max);
        out[pointer(h.param[k])] = std::round(next * 1000.0) / 1000.0;
    }
    return out;
}

}  // namespace makeup

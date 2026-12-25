#pragma once
// arkit_cam.h — what the measurements on a face's own pixels share: small
// vectors and the frame's camera in anchor space. Private to arkit_eyes.cpp
// and arkit_lips.cpp.
#include "arkit_face.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace arkit {

// ── Small math ───────────────────────────────────────────────────────────────
struct V3 { float x = 0.f, y = 0.f, z = 0.f; };
inline V3 v3(float x, float y, float z) { V3 r; r.x = x; r.y = y; r.z = z; return r; }
inline V3 operator+(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
inline V3 operator-(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
inline V3 operator*(V3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) {
    return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
inline float length(V3 a) { return std::sqrt(dot(a, a)); }
inline V3 normalize(V3 a) { const float l = length(a); return l > 1e-12f ? a * (1.f / l) : a; }
inline float smooth01(float t) { t = std::clamp(t, 0.f, 1.f); return t * t * (3.f - 2.f * t); }
inline bool finite3(V3 a) { return std::isfinite(a.x) && std::isfinite(a.y) && std::isfinite(a.z); }
inline V3 vert(const ARKitFace3D& f, int i) { return v3(f.verts[i][0], f.verts[i][1], f.verts[i][2]); }

// Column-major 4x4 (simd_float4x4 memory layout).
inline void mat4_mul(const float* a, const float* b, float* out) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            float acc = 0.f;
            for (int k = 0; k < 4; ++k) acc += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = acc;
        }
}

// ── The frame's camera, in anchor space ──────────────────────────────────────
struct Cam {
    float mv[16], mvp[16], proj[16];
    float W = 0.f, H = 0.f;
    V3 origin;   // camera center

    void setup(const ARKitFace3D& f) {
        mat4_mul(f.view, f.model, mv);
        mat4_mul(f.proj, mv, mvp);
        std::memcpy(proj, f.proj, sizeof(proj));
        W = (float)f.w;
        H = (float)f.h;
        const V3 t = v3(mv[12], mv[13], mv[14]);   // origin = -Rᵀt (rigid view·model)
        origin = v3(-(mv[0] * t.x + mv[1] * t.y + mv[2] * t.z),
                    -(mv[4] * t.x + mv[5] * t.y + mv[6] * t.z),
                    -(mv[8] * t.x + mv[9] * t.y + mv[10] * t.z));
    }
    bool to_px(V3 p, float& x, float& y) const {
        const float cx = mvp[0] * p.x + mvp[4] * p.y + mvp[8] * p.z + mvp[12];
        const float cy = mvp[1] * p.x + mvp[5] * p.y + mvp[9] * p.z + mvp[13];
        const float cw = mvp[3] * p.x + mvp[7] * p.y + mvp[11] * p.z + mvp[15];
        if (cw <= 1e-6f) return false;
        x = (cx / cw * 0.5f + 0.5f) * W;
        y = (0.5f - cy / cw * 0.5f) * H;
        return true;
    }
    // Unit direction of the camera ray through pixel (x, y). ARKit's
    // projection is perspective (clip.w = -z_view): a view-space point
    // (X, Y, -1) lands on ndc = (p0·X + p4·Y - p8, p1·X + p5·Y - p9).
    V3 ray(float x, float y) const {
        const float nx = 2.f * x / W - 1.f + proj[8];
        const float ny = 1.f - 2.f * y / H + proj[9];
        const float det = proj[0] * proj[5] - proj[4] * proj[1];
        const float X = (nx * proj[5] - proj[4] * ny) / det;
        const float Y = (proj[0] * ny - nx * proj[1]) / det;
        const V3 d = v3(X, Y, -1.f);   // view space → anchor space: Rᵀ·d
        return normalize(v3(mv[0] * d.x + mv[1] * d.y + mv[2] * d.z,
                            mv[4] * d.x + mv[5] * d.y + mv[6] * d.z,
                            mv[8] * d.x + mv[9] * d.y + mv[10] * d.z));
    }
    V3 view_dir(V3 a) const {   // anchor → view space direction
        return v3(mv[0] * a.x + mv[4] * a.y + mv[8] * a.z,
                  mv[1] * a.x + mv[5] * a.y + mv[9] * a.z,
                  mv[2] * a.x + mv[6] * a.y + mv[10] * a.z);
    }
    V3 view_point(V3 a) const { return view_dir(a) + v3(mv[12], mv[13], mv[14]); }
    V3 forward() const { return v3(-mv[2], -mv[6], -mv[10]); }   // view -z in anchor space (Rᵀ·(0,0,-1))
};

// Where the camera ray through pixel (x, y) is at v's depth: the rim vertex
// moved within the image plane, so it lands exactly on (x, y) and keeps
// ARKit's depth. (Sliding within the lid's local surface instead turned a
// 1 mm image move near the eye corners — skin steep to the camera — into
// 2–3 mm of depth.)
inline V3 lift(const Cam& cam, float x, float y, V3 v) {
    const V3 d = cam.ray(x, y);
    const V3 fwd = cam.forward();
    return cam.origin + d * (dot(v - cam.origin, fwd) / std::max(dot(d, fwd), 1e-3f));
}

}  // namespace arkit

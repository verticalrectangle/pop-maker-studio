// Shared by every makeup shader; the build puts it in front of each file, after
// "#version 330 core" for the desktop or "#version 450" for SPIR-V → MSL
// (tools/transpile_makeup.py). Only vec4 and mat4 live in uniform blocks, and
// gl_FragCoord counts from the image's top left on both: the GL backend renders
// top row first, as Metal does.
// hfloat, hvec3 and hvec4 are half precision on Metal: colors in linear light, no
// positions, distances or anything that can pass 65504.
#ifdef VULKAN
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#define hfloat float16_t
#define hvec3 f16vec3
#define hvec4 f16vec4
#define BLOCK(n) layout(std140, set = 0, binding = n) uniform
#define TEXTURE(n) layout(set = 0, binding = n) uniform sampler2D
#define VARYING(n) layout(location = n)
#else
#define hfloat float
#define hvec3 vec3
#define hvec4 vec4
#define BLOCK(n) layout(std140) uniform
#define TEXTURE(n) uniform sampler2D
#define VARYING(n)
#endif

// Mirrors FrameUniforms in src/makeup/frame.h, where each member is documented.
BLOCK(0) Frame {
    mat4 mvp;
    mat4 mv;
    vec4 target;
    vec4 scale;
    vec4 ref;
    vec4 light_dir;
    vec4 lens;
    vec4 down;
    vec4 base;
    vec4 base2;
    vec4 contour, bronzer, blush, freckle;
    vec4 opacity;
    vec4 highlight;
    vec4 highlight2;
    vec4 shadow[5];
    vec4 shadow_fx[5];
    vec4 brow;
    vec4 brow2;
    vec4 ink;
    vec4 ink2;
    vec4 water;
    vec4 lip;
    vec4 lip_liner;
    vec4 lip_center;
    vec4 lip2;
    vec4 lip3;
    vec4 lip_box;
    vec4 lip_nrm;
    vec4 lash;
    vec4 stroke[48];
    vec4 lower[24];
    vec4 waterline[24];
    vec4 brow_line[10];
    vec4 lip_outer[40];
    vec4 lip_inner[40];
} f;

float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
#ifdef VULKAN
hfloat luma(hvec3 c) { return dot(c, hvec3(0.2126, 0.7152, 0.0722)); }
#endif
vec3 to_lin(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return mix(pow((c + 0.055) / 1.055, vec3(2.4)), c / 12.92, vec3(lessThanEqual(c, vec3(0.04045))));
}
vec3 to_srgb(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return mix(1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, c * 12.92, vec3(lessThanEqual(c, vec3(0.0031308))));
}
float redness(vec3 c) { return (c.r - c.g) / max(c.r + c.g, 1e-4); }

// A mask-weighted average; `fallback` where nothing was near.
vec3 weighted(vec4 s, vec3 fallback) {
    return mix(fallback, s.rgb / max(s.a, 1e-4), smoothstep(0.01, 0.12, s.a));
}

// The wearer's skin color (mean.frag); the reference skin until it is measured.
vec3 mean_skin(sampler2D means) {
    vec4 m = texelFetch(means, ivec2(0), 0);
    return m.rgb + (1.0 - m.a) * f.ref.rgb;
}

// What the scene does to a color authored on the reference skin: the light's
// tint as the wearer's own skin shows it here, and half of how much brighter or
// deeper that skin is — the rest is their complexion, not the light.
vec3 scene_light(vec3 local_skin, vec3 mean_skin) {
    vec3 tint = (local_skin / max(luma(local_skin), 1e-4)) / (f.ref.rgb / f.ref.w);
    return pow(clamp(tint, 0.4, 2.5), vec3(0.65)) * sqrt(clamp(luma(mean_skin) / f.ref.w, 0.12, 1.8));
}

// One layer of product. Sheer product filters the light the skin returns
// (Beer–Lambert); opaque product replaces the skin but keeps its shading. Both
// land on `color` over the reference skin; on deeper skin the opaque part keeps
// pale pigments visible, on lighter skin it keeps deep ones from washing out.
vec3 pigment(vec3 c, vec3 color, float cover, float opacity, vec3 light, float shade) {
    vec3 sheer = c * pow(clamp(color / f.ref.rgb, 0.002, 4.0), vec3(cover));
    vec3 opaque = mix(c, color * light * shade, min(cover, 1.0));
    return mix(sheer, opaque, opacity);
}

// GGX specular (Schlick Fresnel, F0 = 0.04) for unit vectors.
float ggx(vec3 N, vec3 V, vec3 L, float rough) {
    vec3 H = normalize(L + V);
    float ndh = max(dot(N, H), 0.0), a2 = rough * rough * rough * rough;
    float d = ndh * ndh * (a2 - 1.0) + 1.0;
    float F = 0.04 + 0.96 * pow(1.0 - max(dot(V, H), 0.0), 5.0);
    return a2 / (3.14159265 * d * d) * F * 0.25 * max(dot(N, L), 0.0);
}
// The primary light plus a soft frontal key: shine on a selfie mostly mirrors
// what faces the face — the screen, a ring light, the room in front.
float shine(vec3 N, vec3 V, float rough) {
    return ggx(N, V, f.light_dir.xyz, rough) * f.light_dir.w
         + 0.7 * ggx(N, V, normalize(vec3(0.0, 0.35, 1.0)), rough);
}
// Adds light without clipping what is already bright.
vec3 add_light(vec3 c, vec3 add) { return c + add * max(1.0 - 0.8 * c, 0.0); }

vec2 hash22(ivec2 p) {
    uvec2 q = uvec2(p) * uvec2(1597334677u, 3812015801u);
    q = (q.x ^ q.y) * uvec2(1597334677u, 3812015801u);
    q ^= q >> 15u;
    q *= 2246822519u;
    q ^= q >> 13u;
    return vec2(q & 0xffffffu) / 16777215.0;
}

// Signed distance (px) to the wearer's lip contours; negative inside.
#define POLYGON_DISTANCE(name, points)                                        \
float name(vec2 p) {                                                          \
    float d = 1e12, s = 1.0;                                                  \
    vec2 b = points[39].xy;                                                   \
    for (int i = 0; i < 40; ++i) {                                            \
        vec2 a = points[i].xy, e = b - a, w = p - a;                          \
        vec2 q = w - e * clamp(dot(w, e) / max(dot(e, e), 1e-6), 0.0, 1.0);   \
        d = min(d, dot(q, q));                                                \
        if ((a.y > p.y) != (b.y > p.y) && p.x < e.x * w.y / (e.y == 0.0 ? 1e-6 : e.y) + a.x) s = -s; \
        b = a;                                                                \
    }                                                                         \
    return s * sqrt(d);                                                       \
}
POLYGON_DISTANCE(lip_distance_outer, f.lip_outer)
POLYGON_DISTANCE(lip_distance_inner, f.lip_inner)

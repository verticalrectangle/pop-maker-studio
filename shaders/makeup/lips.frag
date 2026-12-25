// Lips: a quad over the mouth, shaped by the wearer's measured lip contour, so
// it does not depend on where ARKit's mouth loops sit.
TEXTURE(2) u_src;
TEXTURE(3) u_wide;
TEXTURE(4) u_tone;
TEXTURE(5) u_aux;
VARYING(0) in vec4 v_data;
layout(location = 0) out vec4 o_color;

// A lip line is a height over the line between the corners of the mouth: x runs
// 0..1 from corner to corner, heights are in mm toward the chin.
struct Mouth { vec2 corner, along, chin; float wide; };
// The line through points[first + i·dir] as a smooth curve at column x:
// x height, y slope, z and w the points' own z and w.
#define LIP_LINE(name, points)                                                 \
vec4 name(Mouth m, float x, int first, int dir) {                              \
    vec2 p0, p1, p2, p3;                                                       \
    vec4 a = points[first], b = a;                                             \
    int k = 0;                                                                 \
    for (int i = 1; i < 19; ++i)                                               \
        if (dot(points[first + i * dir].xy - m.corner, m.along) <= x * m.wide) k = i; \
    a = points[first + k * dir];                                               \
    b = points[first + (k + 1) * dir];                                         \
    vec4 l = points[first + max(k - 1, 0) * dir], r = points[first + min(k + 2, 19) * dir]; \
    mat2 turn = transpose(mat2(m.along, m.chin));                              \
    p0 = turn * (l.xy - m.corner); p1 = turn * (a.xy - m.corner);              \
    p2 = turn * (b.xy - m.corner); p3 = turn * (r.xy - m.corner);              \
    float w = max(p2.x - p1.x, 1e-3), t = clamp((x * m.wide - p1.x) / w, 0.0, 1.0); \
    float s1 = (p2.y - p0.y) / max(p2.x - p0.x, 1e-3), s2 = (p3.y - p1.y) / max(p3.x - p1.x, 1e-3); \
    float t2 = t * t, t3 = t2 * t;                                             \
    float y = p1.y * (2.0 * t3 - 3.0 * t2 + 1.0) + p2.y * (3.0 * t2 - 2.0 * t3) \
            + w * (s1 * (t3 - 2.0 * t2 + t) + s2 * (t3 - t2));                 \
    return vec4(y / f.scale.x, mix(s1, s2, t), mix(a.zw, b.zw, t));            \
}
LIP_LINE(border_line, f.lip_outer)
LIP_LINE(seam_line, f.lip_inner)

// Smooth noise along a line, −1..1.
float waver(float x) {
    float i = floor(x), t = x - i;
    return 2.0 * mix(hash22(ivec2(int(i) + 512, 3)).x, hash22(ivec2(int(i) + 513, 3)).x, t * t * (3.0 - 2.0 * t)) - 1.0;
}

void main() {
    vec2 px = gl_FragCoord.xy;
    if (px.x < f.scale.w) discard;
    float mm = 1.0 / f.scale.x;
    Mouth m;
    m.corner = f.lip_outer[0].xy;
    m.along = f.lip_outer[19].xy - m.corner;
    m.wide = max(length(m.along), 1.0);
    m.along /= m.wide;
    m.chin = vec2(-m.along.y, m.along.x) * (dot(vec2(-m.along.y, m.along.x), f.down.xy) < 0.0 ? -1.0 : 1.0);
    float x = dot(px - m.corner, m.along) / m.wide, y = dot(px - m.corner, m.chin) * mm;
    vec4 up = border_line(m, x, 0, 1), low = border_line(m, x, 39, -1);
    vec4 up_in = seam_line(m, x, 0, 1), low_in = seam_line(m, x, 39, -1);
    bool lower = y > 0.5 * (up_in.x + low_in.x);
    vec4 rim_at = lower ? low : up;
    // Distances in mm: − inside the lips, − inside the mouth opening.
    float past = max(-x, x - 1.0) * m.wide * mm;
    float edge = max(max((up.x - y) / sqrt(1.0 + up.y * up.y), (y - low.x) / sqrt(1.0 + low.y * low.y)), past);
    float seam = max((up_in.x - y) / sqrt(1.0 + up_in.y * up_in.y), (y - low_in.x) / sqrt(1.0 + low_in.y * low_in.y));
    // Outward across the border, and across the seam away from the opening.
    vec2 g_edge = lower ? normalize(m.chin - m.along * low.y) : normalize(m.along * up.y - m.chin);
    vec2 g_seam = lower ? normalize(m.chin - m.along * low_in.y) : normalize(m.along * up_in.y - m.chin);
    if (f.down.w > 0.5) {
        float a = 1.0 - smoothstep(0.0, 2.0 * mm, min(abs(edge), abs(seam)));
        o_color = vec4(vec3(1.0, 0.3, 0.5) * a, a);
        return;
    }
    vec2 uv = px * f.target.zw;
    vec3 c = to_lin(texture(u_src, uv).rgb);
    // Averages over 0.35 mm (lip lines) and 0.9 mm (what color this spot is).
    vec3 soft = c, around = c;
    for (int i = 0; i < 8; ++i) {
        float w = float(i) * 0.7853982;
        vec2 o = vec2(cos(w), sin(w)) * f.target.zw;
        soft += to_lin(texture(u_src, uv + o * max(0.35 * f.scale.x, 1.0)).rgb);
        around += to_lin(texture(u_src, uv + o * max(0.9 * f.scale.x, 1.5)).rgb);
    }
    around = (around + soft) / 18.0;
    soft /= 9.0;
    vec4 t = textureLod(u_tone, vec2(0.5), 20.0);
    vec3 skin = t.a > 1e-6 ? t.rgb / t.a : f.ref.rgb;
    vec3 local = weighted(texture(u_wide, uv), skin);
    vec4 core = textureLod(u_aux, vec2(0.5), 20.0);
    float own = core.a > 1e-6 ? core.b / core.a : 0.75 * luma(skin);    // the lips' mean luma

    // Where the pixels are clearly skin the edge gives way a little; it never
    // grows. Its softness is the photo's own, so it looks no sharper than the
    // lashes and lids around it.
    float red = redness(around) / max(redness(local), 0.02);
    float across = 2.0 * x - 1.0;
    edge += 0.3 * (1.0 - smoothstep(0.75, 1.0, red)) + 0.12 * waver(rim_at.w * 0.45);
    edge -= f.lip2.y * rim_at.z;
    float blur = f.lip2.x, optics = 1.9 * f.lens.y * mm;
    float fade = mix(sqrt(0.09 + optics * optics), 2.8, blur);
    float cover = 1.0 - smoothstep(-fade * (1.0 + 0.6 * blur), fade * (1.0 - 0.5 * blur), edge);
    cover *= rim_at.z;
    // Teeth: grayer than any lip, seen only while the mouth is open, and often a
    // few millimetres past where the inner contour puts the opening. In the shade
    // of the upper lip they are as red as skin, while a shaded lip turns redder;
    // the blur along the lip's own edge looks the same and is left out.
    float shade = luma(c) / max(own, 1e-4), flesh = redness(soft) / max(redness(local), 0.02);
    float gray = 1.0 - smoothstep(0.5, 0.85, flesh);
    float dim = (1.0 - smoothstep(1.15, 1.35, flesh)) * (1.0 - smoothstep(0.75, 0.95, shade)) * (1.0 - smoothstep(-1.1, -0.5, seam));
    float tooth = max(gray * (1.0 - smoothstep(2.5, 5.0, seam)), dim) * smoothstep(0.3, 0.55, shade)
                * smoothstep(1.0, 2.0, low_in.x - up_in.x);
    // Lips a little apart show each other's shaded inside, which is still lip. An
    // open mouth is not: nothing the skin wears belongs in there either, so the
    // photo itself shows through. The lower lip rolls inward, red for as far as
    // it is seen, and the product wears off along it; the red dark behind a
    // narrow opening takes on what surrounds it.
    float apart = low_in.x - up_in.x, gape = smoothstep(3.0, 7.0, apart);
    float lined = smoothstep(mix(-2.4, -1.6, gape), mix(-1.2, -0.2, gape), seam);
    if (lower) lined = max(lined, smoothstep(-4.0, -0.5, seam) * smoothstep(0.7, 1.0, flesh));
    lined = max(lined, smoothstep(0.9, 1.2, flesh) * (1.0 - smoothstep(0.55, 0.85, shade)) * (1.0 - smoothstep(6.0, 11.0, apart)));
    lined *= 1.0 - tooth;
    cover *= lined;
    float inside = max(gape, tooth) * (1.0 - lined) * (1.0 - smoothstep(-0.5, 0.0, edge));

    // 0 at the border, 1 where the lips meet.
    float depth = max(-edge, 0.0), in_mm = max(seam, 0.0);
    float v = depth / max(depth + in_mm, 1e-3);
    // Pencil: heaviest on the border and gone into the lipstick within a couple of
    // millimetres, with the hand's changing pressure and the lip's own grain.
    float grain = luma(c) / max(luma(soft), 1e-4);
    float press = 1.0 + 0.35 * waver(rim_at.w * 0.23 + 7.0) + 0.15 * waver(rim_at.w * 0.9);
    float rim = f.lip_liner.a * exp(-pow(max(depth, 0.0) / max(1.05 * f.lip2.z * press, 0.1), 1.25))
              * clamp(1.0 + 2.0 * (1.0 - grain), 0.6, 1.3);
    rim = clamp(rim, 0.0, 1.0);
    vec3 product = mix(f.lip.rgb, f.lip_center.rgb, f.lip_center.a * smoothstep(0.3, 0.95, v));
    product = mix(product, f.lip_liner.rgb, rim);

    // Product re-lit by the lips' own light and shade, under the scene's light.
    float gloss = f.lip3.w > 1.5 ? 1.0 : 0.0, matte = f.lip3.w < 0.5 ? 1.0 : 0.0;
    float smoothed = luma(soft) / max(own, 1e-4);
    shade = mix(shade, smoothed, f.lip3.z);
    float wet = max(luma(c) / max(luma(local), 1e-4) - 1.12, 0.0);      // the photo's own highlights
    shade = max(min(shade, 1.35), 0.0);
    // Deep colors leave little light to show form with, so the lips' own shadows
    // — the seam, the folds, the upright creases — count for more.
    float deep = 1.0 - smoothstep(0.03, 0.2, luma(product));
    shade = shade < 1.0 ? pow(shade, mix(1.0, 1.9, deep)) : pow(shade, mix(mix(1.0, 0.85, matte), 1.5, deep));
    vec3 lit = product * scene_light(local, skin);
    float level = mix(own, luma(lit), f.lip3.y);
    vec3 col = lit * level / max(luma(lit), 1e-4) * shade;

    // Two rounded bodies, bent around the teeth: shine gathers off-center and
    // fades toward the corners. The lips' own ridges catch it and their creases
    // break it up; nothing shines along the seam itself.
    vec2 tilt = g_edge * (1.0 - v) - g_seam * v;
    vec3 N = normalize(f.lip_nrm.xyz + vec3(tilt.x * 0.5 + 0.7 * across, -tilt.y * 0.55, 0.0));
    vec3 V = vec3(0.0, 0.0, 1.0);
    float thick = depth + in_mm;                        // a thin upper lip has little room to shine
    float body = smoothstep(0.2, 2.2, depth) * smoothstep(0.9, 3.2, seam) * smoothstep(2.5, 7.0, thick)
               * (1.0 - smoothstep(0.45, 0.85, abs(across)));
    // Even a matte film scatters some light off its surface, whatever its color:
    // broad, strongest where the lip turns to the viewer, broken by the creases.
    float bulge = smoothstep(0.75, 1.3, smoothed) * smoothstep(0.3, 2.0, depth) * smoothstep(0.5, 2.0, seam);
    float film = (0.012 + 0.05 * shine(N, V, 0.62)) * bulge * clamp(1.0 + 5.0 * (grain - 1.0), 0.2, 1.9) * mix(1.0, 0.6, matte);
    float ridge = clamp(1.0 + 7.0 * (grain - 1.0), 0.15, 2.2)
                * smoothstep(0.6, 1.35, smoothed);
    float spec = shine(N, V, mix(0.5, f.lip3.x + 0.08, gloss)) * mix(0.35, 2.4, gloss) * (1.0 - matte);
    float irradiance = luma(local) / 0.45;
    vec3 white = scene_light(local, skin);
    col = add_light(col, white / max(luma(white), 1e-4) * irradiance * f.lip2.w
                             * (body * spec * ridge + deep * film + wet * mix(0.2, 0.35, gloss) * (1.0 - matte)));

    float a = cover * clamp(max(f.lip.a, rim) * f.scale.y, 0.0, 1.0);
    float bare = (1.0 - a) * inside;
    o_color = vec4(to_srgb(col) * a + to_srgb(c) * bare, a + bare);
}

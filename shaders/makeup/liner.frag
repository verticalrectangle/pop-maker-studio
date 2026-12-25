// Eyeliner: signed distance to variable-width strokes in screen space.
TEXTURE(2) u_blur;
TEXTURE(3) u_wide;
TEXTURE(4) u_tone;
VARYING(0) in vec4 v_data;              // x eye index
layout(location = 0) out vec4 o_color;

// x: distance outside the ink in px, y: the stroke's opacity there.
#define STROKE(name, points, count)                                           \
vec2 name(vec2 p, int first) {                                                \
    vec2 best = vec2(1e9, 0.0);                                               \
    for (int i = 0; i < count - 1; ++i) {                                     \
        vec4 a = points[first + i], b = points[first + i + 1];                \
        vec2 e = b.xy - a.xy;                                                 \
        float t = clamp(dot(p - a.xy, e) / max(dot(e, e), 1e-6), 0.0, 1.0);   \
        float d = length(p - a.xy - e * t) - mix(a.z, b.z, t);                \
        if (d < best.x) best = vec2(d, mix(a.w, b.w, t));                     \
    }                                                                         \
    return best;                                                              \
}
STROKE(upper_line, f.stroke, 24)
STROKE(lower_line, f.lower, 12)
STROKE(water_line, f.waterline, 12)

float ink(vec2 d, float soft) { return (1.0 - smoothstep(-soft, soft, d.x)) * d.y; }

void main() {
    vec2 px = gl_FragCoord.xy;
    if (px.x < f.scale.w) discard;
    int e = int(v_data.x + 0.5);
    float lens = f.lens.x, smudge = f.ink2.x * f.ink2.x * 2.2 * f.scale.x;
    if (f.down.w > 0.5) {
        float a = max(ink(upper_line(px, e * 24), 0.7), ink(lower_line(px, e * 12), 0.7));
        o_color = vec4(vec3(1.0, 0.9, 0.0) * a, a);
        return;
    }
    vec2 uv = px * f.target.zw;
    vec4 t = textureLod(u_tone, vec2(0.5), 20.0);
    vec3 skin = t.a > 1e-6 ? t.rgb / t.a : f.ref.rgb;
    vec3 local = weighted(texture(u_blur, uv), weighted(texture(u_wide, uv), skin));
    vec3 light = scene_light(local, skin) * clamp(luma(local) / max(luma(skin), 1e-4), 0.3, 1.5);

    float line = ink(upper_line(px, e * 24), lens + smudge) * f.ink.a;
    line = max(line, ink(lower_line(px, e * 12), lens + 0.25 * f.scale.x + smudge) * f.ink2.y);
    float wet = ink(water_line(px, e * 12), lens) * f.water.a * 0.9;
    line *= f.scale.z;
    wet *= f.scale.z;
    vec3 c = mix(f.water.rgb, f.ink.rgb, line / max(line + wet, 1e-4)) * light;
    float a = line + wet - line * wet;
    o_color = vec4(to_srgb(c) * a, a);
}

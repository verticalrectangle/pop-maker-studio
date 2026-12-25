// Lips: a quad over the mouth, shaped by the wearer's measured lip contour, so
// it does not depend on where ARKit's mouth loops sit.
TEXTURE(2) u_src;
TEXTURE(3) u_wide;
TEXTURE(4) u_tone;
TEXTURE(5) u_aux;
VARYING(0) in vec4 v_data;
layout(location = 0) out vec4 o_color;

void main() {
    vec2 px = gl_FragCoord.xy;
    if (px.x < f.scale.w) discard;
    float mm = 1.0 / f.scale.x, lens = f.lens.x * mm;
    float edge = lip_distance_outer(px) * mm;          // − inside the lips
    float seam = lip_distance_inner(px) * mm;          // − inside the mouth opening
    if (f.down.w > 0.5) {
        float a = 1.0 - smoothstep(0.0, 2.0 * mm, min(abs(edge), abs(seam)));
        o_color = vec4(vec3(1.0, 0.3, 0.5) * a, a);
        return;
    }
    vec2 g_edge = vec2(dFdx(edge), dFdy(edge)), g_seam = vec2(dFdx(seam), dFdy(seam));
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

    // The contour is smooth; real borders waver. Where the pixels show lip or
    // skin clearly, the edge gives way by a fraction of a millimetre.
    float red = redness(around) / max(redness(local), 0.02);
    float across = (px.x - 0.5 * (f.lip_box.x + f.lip_box.z)) / max(0.5 * (f.lip_box.z - f.lip_box.x), 1.0);
    edge += mix(0.45, -0.4, smoothstep(0.85, 1.35, red)) * (1.0 - smoothstep(0.55, 0.8, abs(across)));
    edge -= f.lip2.y;
    float blur = f.lip2.x, fade = mix(0.14 + lens, 2.8, blur);
    float cover = 1.0 - smoothstep(-fade * (1.0 + 0.6 * blur), fade * (1.0 - 0.5 * blur), edge);
    // Teeth: gray and light, next to the opening.
    float shade = luma(c) / max(own, 1e-4);
    float tooth = smoothstep(0.6, 0.25, red) * smoothstep(0.45, 0.8, shade) * (1.0 - smoothstep(0.8, 2.5, seam));
    cover *= smoothstep(-2.4, -1.2, seam) * (1.0 - tooth);

    // 0 at the border, 1 where the lips meet.
    float depth = max(-edge, 0.0), in_mm = max(seam, 0.0);
    float v = depth / max(depth + in_mm, 1e-3);
    float rim = f.lip_liner.a * (1.0 - smoothstep(0.45 * f.lip2.z, 1.3 * f.lip2.z, depth));
    vec3 product = mix(f.lip.rgb, f.lip_center.rgb, f.lip_center.a * smoothstep(0.3, 0.95, v));
    product = mix(product, f.lip_liner.rgb, rim);

    // Product re-lit by the lips' own light and shade, under the scene's light.
    float gloss = f.lip3.w > 1.5 ? 1.0 : 0.0, matte = f.lip3.w < 0.5 ? 1.0 : 0.0;
    float smoothed = luma(soft) / max(own, 1e-4);
    shade = mix(shade, smoothed, f.lip3.z);
    float wet = max(luma(c) / max(luma(local), 1e-4) - 1.12, 0.0);      // the photo's own highlights
    shade = min(shade, 1.35);
    shade = pow(max(shade, 0.0), mix(1.0, 0.85, matte));
    vec3 lit = product * scene_light(local, skin);
    float level = mix(own, luma(lit), f.lip3.y);
    vec3 col = lit * level / max(luma(lit), 1e-4) * shade;

    // Two rounded bodies, bent around the teeth: shine gathers off-center and
    // fades toward the corners. The lips' own ridges catch it and their creases
    // break it up; nothing shines along the seam itself.
    vec2 tilt = normalize(g_edge + vec2(1e-6)) * (1.0 - v) - normalize(g_seam + vec2(1e-6)) * v;
    vec3 N = normalize(f.lip_nrm.xyz + vec3(tilt.x * 0.5 + 0.7 * across, -tilt.y * 0.55, 0.0));
    vec3 V = vec3(0.0, 0.0, 1.0);
    float thick = depth + in_mm;                        // a thin upper lip has little room to shine
    float body = smoothstep(0.2, 2.2, depth) * smoothstep(0.9, 3.2, seam) * smoothstep(2.5, 7.0, thick)
               * (1.0 - smoothstep(0.45, 0.85, abs(across)));
    float ridge = clamp(1.0 + 7.0 * (luma(c) / max(luma(soft), 1e-4) - 1.0), 0.15, 2.2)
                * smoothstep(0.6, 1.35, smoothed);
    float spec = shine(N, V, mix(0.5, f.lip3.x + 0.08, gloss)) * mix(0.35, 2.4, gloss) * (1.0 - matte);
    float irradiance = luma(local) / 0.45;
    vec3 white = scene_light(local, skin);
    col = add_light(col, white / max(luma(white), 1e-4) * irradiance * f.lip2.w
                             * (body * spec * ridge + wet * mix(0.2, 0.35, gloss) * (1.0 - matte)));

    float a = cover * clamp(max(f.lip.a, rim) * f.scale.y, 0.0, 1.0);
    o_color = vec4(to_srgb(col) * a, a);
}

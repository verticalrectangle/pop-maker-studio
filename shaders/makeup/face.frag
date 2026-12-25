// Everything that sits on skin: finish, contour, blush, freckles, highlight,
// eyeshadow, brows. Order follows application.
TEXTURE(2) u_src;
TEXTURE(3) u_prep;       // half: skin color, premultiplied by skin weight
TEXTURE(4) u_blur;       // the same, edge-aware blur at the smoothing size
TEXTURE(5) u_wide;       // eighth: the same, ~8 mm blur
TEXTURE(6) u_tone;
TEXTURE(7) u_aux;
TEXTURE(8) u_skin_map;   // base, concealer, contour, blush
TEXTURE(9) u_lid_map;    // lid, crease, outer corner, lower lid
TEXTURE(10) u_glow_map;  // inner corner, highlight, bronzer, skin that shines
TEXTURE(11) u_freckles;
VARYING(0) in vec2 v_uv;
VARYING(1) in vec3 v_view;
VARYING(2) in vec3 v_nrm;
VARYING(3) in vec3 v_canon;
layout(location = 0) out vec4 o_color;

// Mirror flakes fixed to the skin: each cell of the canonical head holds one,
// turned its own way, and lights up when it reflects a light at the viewer.
// Cells never get smaller than the pixels, so flakes glint instead of flicker;
// between two cell sizes they cross-fade.
float flakes(vec2 mm, float size, float px_mm, vec3 N, vec3 V) {
    float want = max(size, 1.9 * px_mm), octave = max(log2(want / size), 0.0), k = fract(octave);
    vec3 L1 = normalize(f.light_dir.xyz + V), L2 = normalize(normalize(vec3(0.0, 0.35, 1.0)) + V);
    float sum = 0.0;
    for (int i = 0; i < 2; ++i) {
        float cell = size * exp2(floor(octave) + float(i));
        vec2 q = mat2(0.8, -0.6, 0.6, 0.8) * mm / cell;
        ivec2 id = ivec2(floor(q)) + ivec2(4096);
        vec2 h = hash22(id), g = hash22(id + ivec2(7919, 104729));
        vec2 off = fract(q) - 0.5 - (h - 0.5) * 0.35;
        float disc = 1.0 - smoothstep(0.14, 0.42, length(off));
        vec3 n = normalize(N + vec3(g - 0.5, 0.0) * 0.9);
        float a1 = max(dot(n, L1), 0.0), a2 = max(dot(n, L2), 0.0);
        // Most flakes only twinkle dimly; the few turned just right flash.
        float glint = 0.55 * (f.light_dir.w * pow(a1, 10.0) + 0.6 * pow(a2, 10.0)) * h.y
                    + f.light_dir.w * pow(a1, 40.0) * 1.3 + 0.8 * pow(a2, 40.0);
        sum += disc * glint * (0.35 + 0.9 * h.x * h.x) * (i == 0 ? 1.0 - k : k);
    }
    return sum;
}

void main() {
    vec2 px = gl_FragCoord.xy;
    vec2 uv = px * f.target.zw;
    vec3 c0 = to_lin(texture(u_src, uv).rgb);
    vec3 N = normalize(v_nrm), V = normalize(-v_view);
    float ndv = max(dot(N, V), 0.0), face = smoothstep(0.08, 0.32, ndv);
    float px_mm = max(length(fwidth(v_canon)), 1e-3);
    if (f.down.w > 0.5) {                               // alignment check
        vec2 cell = floor(v_uv * 48.0);
        vec3 k = mix(vec3(0.85, 0.15, 0.55), vec3(0.15, 0.85, 0.35), mod(cell.x + cell.y, 2.0));
        o_color = vec4(to_srgb(mix(c0, k * (0.25 + luma(c0)), 0.45)), 1.0);
        return;
    }
    if (px.x < f.scale.w) { o_color = vec4(to_srgb(c0), 1.0); return; }

    vec4 M = texture(u_skin_map, v_uv), E = texture(u_lid_map, v_uv), G = texture(u_glow_map, v_uv);
    vec4 aux = texture(u_aux, uv);
    vec4 t = textureLod(u_tone, vec2(0.5), 20.0);
    vec3 skin = t.a > 1e-6 ? t.rgb / t.a : f.ref.rgb;
    vec3 wide = weighted(texture(u_wide, uv), skin);
    vec4 near = texture(u_prep, uv) * 0.4;
    for (int i = 0; i < 4; ++i) {
        vec2 o = (vec2(float(i & 1), float(i >> 1)) * 2.0 - 1.0) * max(0.3 * f.scale.x, 1.5);
        near += texture(u_prep, uv + o * f.target.zw) * 0.15;
    }

    float lips = 0.0;
    if (px.x > f.lip_box.x && px.x < f.lip_box.z && px.y > f.lip_box.y && px.y < f.lip_box.w)
        lips = 1.0 - smoothstep(-0.2, 1.0, lip_distance_outer(px) / f.scale.x);
    float clear = (1.0 - aux.g) * (1.0 - lips);        // skin, with nothing in front of it
    float amt = f.scale.y, amt1 = f.scale.z;
    float ws = M.r * face * amt1 * clear;

    // 1. Skin finish. The photo splits into pores and hairs, blotches, tone and
    // large-scale light; only the two in the middle are evened out.
    vec3 fine = weighted(near, c0), low = weighted(texture(u_blur, uv), fine);
    vec3 grain = c0 / max(fine, 1e-4), blotch = clamp(fine / max(low, 1e-4), 0.25, 4.0);
    vec3 tone = clamp(low / max(wide, 1e-4), 0.25, 4.0);
    float tone_l = luma(low) / max(luma(wide), 1e-4);
    vec3 tone_c = tone / max(tone_l, 1e-4);
    float cov = f.base.x, hair = 1.0 - aux.r;
    float k_blotch = clamp(0.85 * f.base.z + 0.35 * cov, 0.0, 0.95) * hair;
    float k_tone = 0.3 * cov, k_chroma = clamp(0.8 * cov + f.base.y, 0.0, 0.95);
    vec3 even = grain * pow(blotch, vec3(1.0 - k_blotch)) * pow(tone_c, vec3(1.0 - k_chroma))
              * pow(tone_l, 1.0 - k_tone) * wide;
    vec3 c = mix(c0, even, ws * step(1e-3, cov + f.base.y + f.base.z));
    vec3 wide_c = wide / max(luma(wide), 1e-4), skin_c = skin / max(luma(skin), 1e-4);
    c *= mix(vec3(1.0), pow(skin_c / wide_c, vec3(0.35)), ws * k_chroma);

    // Concealer brings the trough under the eye to the color of the cheek below it.
    float con = M.g * face * amt1 * clear;
    if (con * (f.base2.x + f.base2.y) > 0.0) {
        vec3 cheek = weighted(texture(u_wide, uv + f.down.xy * 15.0 * f.target.zw), wide);
        vec3 here = mix(low, wide, 0.35);
        c *= mix(vec3(1.0), clamp(cheek / max(here, 1e-4), 0.8, 1.7), con * 0.75 * f.base2.x);
        c *= 1.0 + 0.22 * f.base2.y * con;
    }
    c *= 1.0 + f.base.w * ws;

    // Shine that is already in the photo: matte takes it down, dewy skin and
    // highlighter build on it.
    float own_shine = clamp(luma(c0) / max(luma(wide), 1e-4) - 1.0, 0.0, 1.0);
    float ratio = luma(c) / max(luma(wide), 1e-4), over = max(ratio - 1.02, 0.0);
    c *= mix(1.0, (min(ratio, 1.02) + 0.3 * over) / max(ratio, 1e-4), max(-f.base2.z, 0.0) * ws);

    // 2. Pigment. Powder settles into texture, so soft edges follow the skin.
    vec3 light = scene_light(wide, skin);
    float shade = luma(c) / max(luma(skin), 1e-4);
    float grip = clamp(1.0 + 1.6 * (1.0 - luma(fine) / max(luma(low), 1e-4)) + 0.7 * (1.0 - luma(grain)), 0.6, 1.4);
    float k = amt * face * clear * grip;
    c = pigment(c, f.contour.rgb,  M.b * f.contour.a * k, f.opacity.x, light, shade);
    c = pigment(c, f.bronzer.rgb,  G.b * f.bronzer.a * k, f.opacity.y, light, shade);
    // Light skin shows more color than skin in shadow.
    float lit = clamp(pow(luma(low) / max(luma(skin), 1e-4), 1.1), 0.35, 1.1);
    c = pigment(c, f.blush.rgb,    M.a * f.blush.a * k * lit, f.opacity.z, light, shade);
    c = pigment(c, f.freckle.rgb,  texture(u_freckles, v_uv).r * f.freckle.a * amt * face * clear, f.opacity.w, light, shade);

    // 3. Eyeshadow, light zones to dark.
    float zone[5];
    zone[0] = E.r; zone[1] = E.g; zone[2] = E.b; zone[3] = E.a; zone[4] = G.r;
    float sheen = 0.0, sparkle = 0.0, flake = 0.3, most = 0.0;
    vec3 metal = vec3(0.0);
    for (int i = 0; i < 5; ++i) {
        float z = zone[i] * f.shadow[i].a * amt * face * (1.0 - aux.g);
        if (z <= 0.0) continue;
        c = pigment(c, f.shadow[i].rgb, z * mix(grip, 1.0, 0.5), f.shadow_fx[i].w, light, shade);
        sheen += z * f.shadow_fx[i].x;
        sparkle += z * f.shadow_fx[i].y;
        metal += z * f.shadow_fx[i].x * f.shadow[i].rgb;
        if (z * f.shadow_fx[i].y > most) { most = z * f.shadow_fx[i].y; flake = f.shadow_fx[i].z; }
    }
    float irradiance = luma(wide) / 0.45;
    vec3 white = light / max(luma(light), 1e-4);        // what a white shine looks like here
    if (sheen > 0.0) {
        metal /= sheen;
        vec3 tint = mix(vec3(1.0), metal / max(luma(metal), 1e-4), 0.7) * white;
        float s = shine(N, V, 0.5) * 1.6 + 0.10 * smoothstep(0.3, 1.0, ndv);
        c = add_light(c, tint * irradiance * sheen * s * (0.6 + 0.4 * grip));
        if (sparkle > 0.0)
            c = add_light(c, mix(tint, white, 0.4) * irradiance * sparkle
                               * flakes(v_canon.xy + 0.4 * v_canon.z, flake, px_mm, N, V));
    }

    // 4. Highlighter and dewy skin: a broad glow that is strongest where the
    // photo already shines.
    float follow = 0.45 + 3.5 * own_shine;
    float hl = G.g * f.highlight.a * amt * face * clear;
    if (hl > 0.0) {
        float s = shine(N, V, f.highlight2.x) * 0.9 + 0.16 * f.highlight2.y * smoothstep(0.2, 0.9, ndv);
        c = add_light(c, f.highlight.rgb * light * irradiance * hl * s * follow * hair);
    }
    float dew = max(f.base2.z, 0.0) * G.a * face * amt1 * clear;
    if (dew > 0.0)
        c = add_light(c, white * irradiance * dew * hair
                             * (shine(N, V, 0.36) * 0.7 * follow + 0.12 * own_shine));

    // 5. Brows: the wearer's own hairs, found as what is darker than skin near
    // the brow line. The fill only goes where hairs are close by.
    if (f.brow2.z > 0.5 && f.brow.a + f.brow2.x > 0.0 && v_canon.y > 18.0 && v_canon.y < 62.0) {
        float d = 1e9;
        for (int s = 0; s < 10; s += 5)
            for (int i = 0; i < 4; ++i) {
                vec4 a = f.brow_line[s + i], b = f.brow_line[s + i + 1];
                vec2 e = b.xy - a.xy;
                float h = clamp(dot(px - a.xy, e) / max(dot(e, e), 1e-6), 0.0, 1.0);
                d = min(d, length(px - a.xy - e * h) - mix(a.z, b.z, h));
            }
        float near_brow = 1.0 - smoothstep(0.25 * f.brow2.y, f.brow2.y + 1.0, d / f.scale.x);
        float strand = smoothstep(0.1, 0.55, 1.0 - luma(c0) / max(luma(wide), 1e-4));
        float dense = smoothstep(0.12, 0.7, textureLod(u_aux, uv, 3.0).g);
        float fill = near_brow * (0.55 * strand + 0.4 * dense * (1.0 - 0.6 * strand)) * f.brow.a * amt * face;
        c *= pow(f.brow.rgb / f.ref.rgb, vec3(fill * 0.75));
        vec3 dyed = f.brow.rgb * light * luma(c) / max(luma(f.brow.rgb * light), 1e-4);
        c = mix(c, dyed, clamp(near_brow * max(strand, 0.5 * dense) * f.brow2.x * amt1 * face, 0.0, 1.0));
    }
    o_color = vec4(to_srgb(c), 1.0);
}

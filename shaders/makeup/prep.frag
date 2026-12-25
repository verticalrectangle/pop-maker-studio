// Half resolution, on the mesh.
// o_skin: camera color in linear light, premultiplied by how much it is skin.
// o_aux:  r hair strands, g anything that is not skin (hair, frames, brows),
//         b lip luma × weight, a that weight.
BLOCK(1) Pass { vec4 size; vec4 blur; } p;
TEXTURE(2) u_src;
TEXTURE(3) u_tone;
TEXTURE(4) u_skin_map;
VARYING(0) in vec2 v_uv;
VARYING(1) in vec3 v_view;
VARYING(2) in vec3 v_nrm;
VARYING(3) in vec3 v_canon;
layout(location = 0) out vec4 o_skin;
layout(location = 1) out vec4 o_aux;

// How much of a line, dark or light, runs through the middle of a 3×3 patch:
// the larger curvature of luma, unless it is as large across (a mole, a pore).
float line(float s[9]) {
    float xx = s[3] + s[5] - 2.0 * s[4], yy = s[1] + s[7] - 2.0 * s[4];
    float xy = 0.25 * (s[0] + s[8] - s[2] - s[6]);
    float m = 0.5 * (xx + yy), d = sqrt(0.25 * (xx - yy) * (xx - yy) + xy * xy);
    return max(max(m + d - 2.0 * abs(m - d), d - m - 2.0 * abs(m + d)), 0.0) / max(s[4] + 0.5 * m, 0.05);
}

void main() {
    vec2 uv = gl_FragCoord.xy * p.size.xy;
    vec4 t = textureLod(u_tone, vec2(0.5), 20.0);
    vec3 skin = t.a > 1e-6 ? t.rgb / t.a : f.ref.rgb;

    float r = max(0.32 * f.scale.x, 1.2);
    float fine[9], wide[9];
    vec3 sum = vec3(0.0), c = vec3(0.0);
    for (int i = 0; i < 9; ++i) {
        vec2 o = vec2(float(i % 3 - 1), float(i / 3 - 1));
        vec3 a = texture(u_src, uv + o * r * f.target.zw).rgb;
        vec3 b = texture(u_src, uv + o * 2.4 * r * f.target.zw).rgb;
        fine[i] = luma(a);
        wide[i] = luma(b);
        sum += to_lin(a) + to_lin(b);
        if (i == 4) c = to_lin(a);
    }
    sum /= 18.0;
    float strand = smoothstep(0.05, 0.14, max(line(fine), 0.8 * line(wide)));

    // Hair is both darker and grayer than this wearer's skin; skin in shadow is
    // darker but keeps its color.
    float dark = log2(max(luma(skin), 1e-4) / max(luma(sum), 1e-4));
    float gray = 1.0 - clamp(redness(sum) / max(redness(skin), 0.02), 0.0, 1.2);
    float other = smoothstep(1.5, 2.6, dark + 2.0 * max(gray, 0.0) * smoothstep(0.4, 1.2, dark));
    // Lash roots, liner and lid folds are dark too: there the lid mask decides.
    vec2 e = vec2((abs(v_canon.x) - 32.0) / 20.0, (v_canon.y - 23.0) / 10.5);
    other *= smoothstep(0.7, 1.4, dot(e, e));

    float face = smoothstep(0.08, 0.32, dot(normalize(v_nrm), normalize(-v_view)));
    float w = texture(u_skin_map, v_uv).r * face * (1.0 - other) * (1.0 - 0.8 * strand);

    float lip = 0.0;
    vec2 px = uv * f.target.xy;
    if (px.x > f.lip_box.x && px.x < f.lip_box.z && px.y > f.lip_box.y && px.y < f.lip_box.w) {
        float o = lip_distance_outer(px), n = lip_distance_inner(px);
        float mm = 1.0 / f.scale.x;
        lip = smoothstep(0.8, 1.6, -o * mm) * smoothstep(0.6, 1.4, n * mm);
        w *= smoothstep(0.3, 1.5, o * mm);
    }
    o_skin = vec4(c * w, w);
    o_aux = vec4(strand, other, luma(c) * lip, lip);
}

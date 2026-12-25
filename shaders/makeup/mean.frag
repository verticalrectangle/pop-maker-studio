// The wearer's mean colors, which every product is matched to: pixel 0 their
// skin, pixel 1 (red) the luma of their bare lips. Premultiplied by how much of
// it has been measured. They follow the picture over a fraction of a second, so
// a pose or a hair across the cheek never shows as a step in color; a change
// too large to be anything but the light is followed at once.
TEXTURE(2) u_src;
TEXTURE(3) u_tone;
TEXTURE(4) u_last;
layout(location = 0) out vec4 o_mean;

vec4 skin_now() {
    // Each tap between four texels, so every texel counts the same.
    ivec2 size = textureSize(u_tone, 2), n = (size + 1) / 2;
    vec4 sum = vec4(0.0);
    for (int y = 0; y < n.y; ++y)
        for (int x = 0; x < n.x; ++x)
            sum += textureLod(u_tone, vec2(2 * ivec2(x, y) + 1) / vec2(size), 2.0);
    return vec4(sum.rgb / max(sum.a, 1e-6), smoothstep(1e-4, 1e-3, sum.a / float(n.x * n.y)));
}

vec4 lips_now() {
    float sum = 0.0, seen = 0.0;
    for (int l = 0; l < 2; ++l)
        for (int i = 0; i < 20; ++i) {
            vec2 a = f.lip_outer[l * 20 + i].xy, b = f.lip_inner[l * 20 + i].xy;
            float height = distance(a, b) / f.scale.x;
            for (int k = 0; k < 5; ++k) {
                float t = (float(k) + 0.5) / 5.0;
                float w = height * smoothstep(0.8, 1.6, height * t) * smoothstep(0.6, 1.4, height * (1.0 - t));
                sum += w * luma(to_lin(texture(u_src, mix(a, b, t) * f.target.zw).rgb));
                seen += w;
            }
        }
    return vec4(sum / max(seen, 1e-6), 0.0, 0.0, smoothstep(5.0, 50.0, seen));
}

void main() {
    ivec2 at = ivec2(gl_FragCoord.xy);
    vec4 now = at.x == 0 ? skin_now() : lips_now(), last = texelFetch(u_last, at, 0);
    float follow = f.lens.z;                 // 0 the same frame again, 1 nothing to continue from
    if (follow >= 1.0) { o_mean = vec4(now.rgb * now.a, now.a); return; }
    vec3 step = abs(log2(max(now.rgb, 1e-3) * last.a / max(last.rgb, 1e-3)));
    if (follow > 0.0) follow = mix(follow, 1.0, smoothstep(0.4, 1.2, max(step.r, max(step.g, step.b)) * last.a));
    o_mean = mix(last, vec4(now.rgb, 1.0), follow * now.a);
}
